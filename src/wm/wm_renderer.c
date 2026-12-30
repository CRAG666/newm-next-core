#define _POSIX_C_SOURCE 200809L

#include <assert.h>
#include <drm.h>
#include <drm_fourcc.h>
#include <errno.h>
#include <glob.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>
#include <wayland-server.h>
#include <wlr/render/drm_syncobj.h>
#include <wlr/render/egl.h>
#include <wlr/render/gles2.h>
#include <wlr/render/pixman.h>
#include <wlr/render/wlr_renderer.h>
#include <wlr/types/wlr_linux_dmabuf_v1.h>
#include <wlr/types/wlr_linux_drm_syncobj_v1.h>
#include <wlr/util/log.h>
#include <wlr/util/region.h>
#include <wlr/util/transform.h>

#include "wm/wm.h"
#include "wm/wm_output.h"
#include "wm/wm_icc.h"
#include "wm/wm_renderer.h"
#include "wm/wm_server.h"
#include "wm/wm_shader_cache.h"
#include "wm/wm_upload.h"
#include "wm/wm_config.h"

#ifdef WM_CUSTOM_RENDERER

/* Private to wlroots - the reason for linking it statically */
#include <GLES3/gl3.h>
#include <render/gles2.h>
#include <util/matrix.h>

#include "wm/shaders/wm_shaders.h"

#include "quad_shaders.h"


static const GLfloat verts[] = {
    1, 0, // top right
    0, 0, // top left
    1, 1, // bottom right
    0, 1, // bottom left
};

static const GLfloat quad_verts[] = {
     1, -1, // top right
    -1, -1, // top left
     1, 1, // bottom right
    -1, 1, // bottom left
};

static const GLfloat quad_texcoord[] = {
    1, 0, // top right
    0, 0, // top left
    1, 1, // bottom right
    0, 1, // bottom left
};

static void matrix_transpose(float mat[static 9], const float a[static 9]) {
    float transposed[9] = {
        a[0], a[3], a[6],
        a[1], a[4], a[7],
        a[2], a[5], a[8],
    };
    memcpy(mat, transposed, sizeof(transposed));
}

/* NVIDIA does not define GL_FRAGMENT_PRECISION_HIGH. Without, coordinates are off by up to half a pixel towards the right and the bottom */
static const char* precision_of(GLuint type, const GLchar* src){
    GLint range[2], bits = 0;
    if(type != GL_FRAGMENT_SHADER || !strncmp(src, "#version", 8)) return "";
    glGetShaderPrecisionFormat(type, GL_HIGH_FLOAT, range, &bits);
    return bits > 0 ? "#define PRECISION highp\n" : "#define PRECISION mediump\n";
}

static GLuint compile_shader(struct wlr_gles2_renderer *renderer, GLuint type,
                             const GLchar *src) {
    push_gles2_debug(renderer);

    GLuint shader = glCreateShader(type);
    glShaderSource(shader, 2, (const GLchar*[]){ precision_of(type, src), src }, NULL);
    glCompileShader(shader);

    GLint ok;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
    if (ok == GL_FALSE) {
        char message[512] = "";
        glGetShaderInfoLog(shader, sizeof(message), NULL, message);
        wlr_log(WLR_ERROR, "Could not compile a shader: %s", message);
        glDeleteShader(shader);
        shader = 0;
    }

    pop_gles2_debug(renderer);
    return shader;
}

static GLuint wm_renderer_link_program(struct wm_renderer *renderer,
                                const GLchar *vert_src,
                                const GLchar *frag_src) {
    struct wlr_gles2_renderer *gles2_renderer =
        gles2_get_renderer(renderer->wlr_renderer);
    push_gles2_debug(gles2_renderer);

    GLuint vert = compile_shader(gles2_renderer, GL_VERTEX_SHADER,
                                 vert_src);
    if (!vert) {
        goto error;
    }

    GLuint frag = compile_shader(gles2_renderer,
                                 GL_FRAGMENT_SHADER, frag_src);
    if (!frag) {
        glDeleteShader(vert);
        goto error;
    }

    GLuint prog = glCreateProgram();
    glAttachShader(prog, vert);
    glAttachShader(prog, frag);
    glLinkProgram(prog);

    glDetachShader(prog, vert);
    glDetachShader(prog, frag);
    glDeleteShader(vert);
    glDeleteShader(frag);

    GLint ok;
    glGetProgramiv(prog, GL_LINK_STATUS, &ok);
    if (ok == GL_FALSE) {
        char message[512] = "";
        glGetProgramInfoLog(prog, sizeof(message), NULL, message);
        wlr_log(WLR_ERROR, "Could not link a shader: %s", message);
        glDeleteProgram(prog);
        goto error;
    }

    pop_gles2_debug(gles2_renderer);
    return prog;

error:
    pop_gles2_debug(gles2_renderer);
    return 0;
}

static bool init_quad_shaders(struct wm_renderer* renderer){
    wlr_log(WLR_DEBUG, "Setting up quad shaders");
    /* Quad shader */
    renderer->quad_shader.shader = wm_renderer_link_program(renderer, quad_vertex_src, quad_fragment_src);
    if(!renderer->quad_shader.shader) return false;

    renderer->quad_shader.tex = glGetUniformLocation(renderer->quad_shader.shader, "tex");
    renderer->quad_shader.pos_attrib = glGetAttribLocation(renderer->quad_shader.shader, "pos");
    renderer->quad_shader.tex_attrib = glGetAttribLocation(renderer->quad_shader.shader, "texcoord");

    /* Downsample shader */
    renderer->downsample_shader.shader = wm_renderer_link_program(renderer, quad_vertex_src, quad_fragment_downsample_src);
    if(!renderer->downsample_shader.shader) return false;

    renderer->downsample_shader.tex = glGetUniformLocation(renderer->downsample_shader.shader, "tex");
    renderer->downsample_shader.pos_attrib = glGetAttribLocation(renderer->downsample_shader.shader, "pos");
    renderer->downsample_shader.tex_attrib = glGetAttribLocation(renderer->downsample_shader.shader, "texcoord");

    renderer->downsample_shader.halfpixel = glGetUniformLocation(renderer->downsample_shader.shader, "halfpixel");
    renderer->downsample_shader.offset = glGetUniformLocation(renderer->downsample_shader.shader, "offset");

    /* Upsample shader */
    renderer->upsample_shader.shader = wm_renderer_link_program(renderer, quad_vertex_src, quad_fragment_upsample_src);
    if(!renderer->upsample_shader.shader) return false;

    renderer->upsample_shader.tex = glGetUniformLocation(renderer->upsample_shader.shader, "tex");
    renderer->upsample_shader.pos_attrib = glGetAttribLocation(renderer->upsample_shader.shader, "pos");
    renderer->upsample_shader.tex_attrib = glGetAttribLocation(renderer->upsample_shader.shader, "texcoord");

    renderer->upsample_shader.halfpixel = glGetUniformLocation(renderer->upsample_shader.shader, "halfpixel");
    renderer->upsample_shader.offset = glGetUniformLocation(renderer->upsample_shader.shader, "offset");
    renderer->upsample_shader.width = glGetUniformLocation(renderer->upsample_shader.shader, "width");
    renderer->upsample_shader.height = glGetUniformLocation(renderer->upsample_shader.shader, "height");
    renderer->upsample_shader.padding_l = glGetUniformLocation(renderer->upsample_shader.shader, "padding_l");
    renderer->upsample_shader.padding_t = glGetUniformLocation(renderer->upsample_shader.shader, "padding_t");
    renderer->upsample_shader.padding_r = glGetUniformLocation(renderer->upsample_shader.shader, "padding_r");
    renderer->upsample_shader.padding_b = glGetUniformLocation(renderer->upsample_shader.shader, "padding_b");
    renderer->upsample_shader.cornerradius = glGetUniformLocation(renderer->upsample_shader.shader, "cornerradius");
    return true;
}

static bool wm_renderer_link_texture_shader(struct wm_renderer *renderer,
                                     struct wm_renderer_texture_shader *shader,
                                     const GLchar *vert_src,
                                     const GLchar *frag_src) {
    shader->shader = wm_renderer_link_program(renderer, vert_src, frag_src);
    if(!shader->shader) return false;

    shader->proj = glGetUniformLocation(shader->shader, "proj");
    shader->tex = glGetUniformLocation(shader->shader, "tex");
    shader->alpha = glGetUniformLocation(shader->shader, "alpha");
    shader->bounds = glGetUniformLocation(shader->shader, "bounds");
    shader->taps = glGetUniformLocation(shader->shader, "taps");
    shader->tap_step = glGetUniformLocation(shader->shader, "tap_step");
    shader->width = glGetUniformLocation(shader->shader, "width");
    shader->height = glGetUniformLocation(shader->shader, "height");
    shader->padding_l = glGetUniformLocation(shader->shader, "padding_l");
    shader->padding_t = glGetUniformLocation(shader->shader, "padding_t");
    shader->padding_r = glGetUniformLocation(shader->shader, "padding_r");
    shader->padding_b = glGetUniformLocation(shader->shader, "padding_b");
    shader->cornerradius = glGetUniformLocation(shader->shader, "cornerradius");
    shader->lock_perc = glGetUniformLocation(shader->shader, "lock_perc");

    shader->pos_attrib = glGetAttribLocation(shader->shader, "pos");
    shader->tex_attrib = glGetAttribLocation(shader->shader, "texcoord");
    return true;
}

void wm_renderer_init_texture_shaders(struct wm_renderer* renderer, int n_shaders){
    renderer->texture_shaders = calloc(n_shaders, sizeof(struct wm_renderer_texture_shaders));
    renderer->n_texture_shaders = n_shaders;
}

bool wm_renderer_add_texture_shaders(
    struct wm_renderer *renderer, const char *name, const GLchar *vert_src,
    const GLchar *frag_src_rgba, const GLchar *frag_src_rgbx,
    const GLchar *frag_src_ext) {

    struct wlr_gles2_renderer *gles2_renderer =
        gles2_get_renderer(renderer->wlr_renderer);

    int i = 0;
    for (; i < renderer->n_texture_shaders; i++) {
        if (!renderer->texture_shaders[i].name)
            break;
    }
    assert(i < renderer->n_texture_shaders);

    renderer->texture_shaders[i].name = strdup(name);

    return wm_renderer_link_texture_shader(renderer, &renderer->texture_shaders[i].rgba, vert_src, frag_src_rgba) &&
        wm_renderer_link_texture_shader(renderer, &renderer->texture_shaders[i].rgbx, vert_src, frag_src_rgbx) &&
        (!gles2_renderer->exts.OES_egl_image_external ||
            wm_renderer_link_texture_shader(renderer, &renderer->texture_shaders[i].ext, vert_src, frag_src_ext));
}

void wm_renderer_init_primitive_shaders(struct wm_renderer* renderer, int n_shaders){
    renderer->primitive_shaders = calloc(n_shaders, sizeof(struct wm_renderer_primitive_shader));
    renderer->n_primitive_shaders = n_shaders;
}

bool wm_renderer_add_primitive_shader(struct wm_renderer *renderer,
                                      const char *name, const GLchar *vert_src,
                                      const GLchar *frag_src, int n_params_int, int n_params_float) {

    int i = 0;
    for (; i < renderer->n_primitive_shaders; i++) {
        if (!renderer->primitive_shaders[i].name)
            break;
    }
    assert(i < renderer->n_primitive_shaders);

    wlr_log(WLR_DEBUG, "Adding shader %s at %d", name, i);

    renderer->primitive_shaders[i].name = strdup(name);
    renderer->primitive_shaders[i].n_params_float = n_params_float;
    renderer->primitive_shaders[i].n_params_int = n_params_int;

    renderer->primitive_shaders[i].shader = wm_renderer_link_program(renderer, vert_src, frag_src);
    if(!renderer->primitive_shaders[i].shader) return false;

    renderer->primitive_shaders[i].proj = glGetUniformLocation(renderer->primitive_shaders[i].shader, "proj");
    renderer->primitive_shaders[i].alpha = glGetUniformLocation(renderer->primitive_shaders[i].shader, "alpha");
    renderer->primitive_shaders[i].width = glGetUniformLocation(renderer->primitive_shaders[i].shader, "width");
    renderer->primitive_shaders[i].height = glGetUniformLocation(renderer->primitive_shaders[i].shader, "height");
    renderer->primitive_shaders[i].cornerradius = glGetUniformLocation(renderer->primitive_shaders[i].shader, "cornerradius");
    renderer->primitive_shaders[i].scale = glGetUniformLocation(renderer->primitive_shaders[i].shader, "scale");
    renderer->primitive_shaders[i].pos_attrib = glGetAttribLocation(renderer->primitive_shaders[i].shader, "pos");
    renderer->primitive_shaders[i].tex_attrib = glGetAttribLocation(renderer->primitive_shaders[i].shader, "texcoord");

    if(n_params_float){
        renderer->primitive_shaders[i].params_float = glGetUniformLocation(renderer->primitive_shaders[i].shader, "params_float");
    }
    if(n_params_int){
        renderer->primitive_shaders[i].params_int = glGetUniformLocation(renderer->primitive_shaders[i].shader, "params_int");
    }
    return true;
}

#endif

void wm_renderer_select_texture_shaders(struct wm_renderer *renderer,
                                        const char *name) {
#ifdef WM_CUSTOM_RENDERER
    int i = 0;
    for (; i < renderer->n_texture_shaders; i++) {
        if (renderer->texture_shaders[i].name && !strcmp(renderer->texture_shaders[i].name, name))
            break;
    }

    if (i < renderer->n_texture_shaders){
        renderer->texture_shaders_selected = renderer->texture_shaders + i;
    }else{
        wlr_log(WLR_INFO, "Could not find texture shaders '%s' - defaulting", name);
        renderer->texture_shaders_selected = renderer->texture_shaders;
    }
#endif
}

void wm_renderer_select_primitive_shader(struct wm_renderer *renderer,
                                         const char *name) {
#ifdef WM_CUSTOM_RENDERER
    int i = 0;
    for (; i < renderer->n_primitive_shaders; i++) {
        if (renderer->primitive_shaders[i].name && !strcmp(renderer->primitive_shaders[i].name, name))
            break;
    }
    if (i < renderer->n_primitive_shaders){
        renderer->primitive_shader_selected = renderer->primitive_shaders + i;
    }else{
        wlr_log(WLR_INFO, "Could not find primitive shader '%s' - defaulting", name);
        renderer->primitive_shader_selected = renderer->primitive_shaders;
    }
#endif
}

bool wm_renderer_check_primitive_params(struct wm_renderer* renderer, int n_int, int n_float){
#ifdef WM_CUSTOM_RENDERER
    if(!renderer->primitive_shader_selected) return false;

    if(n_int < renderer->primitive_shader_selected->n_params_int){
        wlr_log(WLR_ERROR, "Not enough int parameters (%d) for shader %s (%d)", n_int, renderer->primitive_shader_selected->name, renderer->primitive_shader_selected->n_params_int);
        return false;
    }
    if(n_float < renderer->primitive_shader_selected->n_params_float){
        wlr_log(WLR_ERROR, "Not enough float parameters (%d) for shader %s (%d)", n_float, renderer->primitive_shader_selected->name, renderer->primitive_shader_selected->n_params_float);
        return false;
    }
#endif

    return true;
}

/* Transformed output coordinates -> buffer coordinates */
static void region_to_buffer(struct wm_renderer* renderer, pixman_region32_t* dst, pixman_region32_t* src){
    int width, height;
    wlr_output_transformed_resolution(renderer->current->wlr_output, &width, &height);
    wlr_region_transform(dst, src,
            wlr_output_transform_invert(renderer->current->wlr_output->transform), width, height);
}

/* What is damaged of the box, in buffer coordinates */
static void init_clip(struct wm_renderer* renderer, pixman_region32_t* clip, pixman_region32_t* damage, struct wlr_box* box){
    pixman_region32_init(clip);
    pixman_region32_intersect_rect(clip, damage, box->x, box->y, box->width, box->height);
    region_to_buffer(renderer, clip, clip);
}

#ifdef WM_CUSTOM_RENDERER

#define MAX_TAPS 8 // As in generate_texture_shaders.py

/*
 * Linear filtering takes into account two texels in each direction, further away windows need more. The bigger the reduction the
 * fewer pixels there are, so altogether this is never more than the size of the texture
 */
struct reduction {
    float taps;
    float step; // In texels
};

static struct reduction reduce(double texels, double pixels){
    double ratio = texels / pixels;
    if(ratio < 1.001) return (struct reduction){ 1., 0. };
    /* In between 1 and 2 pixels do not begin where texels do, at exactly 2 a single one is their average */
    double taps = ratio < 1.999 ? 2. : fmin(MAX_TAPS, ceil(ratio / 2. - .001));
    return (struct reduction){ taps, ratio < 2. ? ratio - 1. : ratio / taps };
}

/* The state is set once, no matter how many parts there are to be drawn */
static void draw_quad(pixman_region32_t* clip){
    int n;
    const pixman_box32_t* rects = pixman_region32_rectangles(clip, &n);
    glEnable(GL_SCISSOR_TEST);
    for(int i=0; i<n; i++){
        glScissor(rects[i].x1, rects[i].y1, rects[i].x2 - rects[i].x1, rects[i].y2 - rects[i].y1);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    }
}

static bool is_whole(double texels, double pixels){
    double magnify = pixels / texels;
    return fabs(magnify - round(magnify)) * texels < 1.;
}

static bool render_subtexture_with_matrix(
    struct wm_renderer *renderer, const struct wm_renderer_texture_shaders* shaders, pixman_region32_t* clip, bool blend, struct wlr_texture *wlr_texture,
    const struct wlr_fbox *box, enum wl_output_transform transform, const float matrix[static 9], float alpha,
    const struct wlr_box *display_box, double padding_l, double padding_t,
    double padding_r, double padding_b, float corner_radius, double lock_perc) {

    struct wlr_gles2_renderer *gles2_renderer =
        gles2_get_renderer(renderer->wlr_renderer);
    struct wlr_gles2_texture *texture = gles2_get_texture(wlr_texture);

    const struct wm_renderer_texture_shader *shader = NULL;

    switch (texture->target) {
    case GL_TEXTURE_2D:
        if (texture->has_alpha) {
            shader = &shaders->rgba;
        } else {
            shader = &shaders->rgbx;
        }
        break;
    case GL_TEXTURE_EXTERNAL_OES:
        shader = &shaders->ext;

        if (!gles2_renderer->exts.OES_egl_image_external) {
            wlr_log(WLR_ERROR, "Failed to render texture: "
                               "GL_TEXTURE_EXTERNAL_OES not supported");
            return false;
        }
        break;
    default:
        abort();
    }

    float gl_matrix[9];
    wlr_matrix_multiply(gl_matrix, renderer->projection, matrix);

    // OpenGL ES 2 requires the glUniformMatrix3fv transpose parameter to be set
    // to GL_FALSE
    matrix_transpose(gl_matrix, gl_matrix);

    push_gles2_debug(gles2_renderer);

    if(blend) glEnable(GL_BLEND);
    else glDisable(GL_BLEND);

    glActiveTexture(GL_TEXTURE0);
    glBindTexture(texture->target, texture->tex);

    /* The quad covers what is displayed, the texture might be rotated */
    bool rotated = transform & WL_OUTPUT_TRANSFORM_90;
    double width = rotated ? display_box->height : display_box->width, height = rotated ? display_box->width : display_box->height;
    struct reduction u = reduce(box->width, width);
    struct reduction v = reduce(box->height, height);

    /* Crisp on HiDPI outputs, smooth while animating. Pixels stay exactly the same, no matter how precise the GPU is */
    GLint filter = is_whole(box->width, width) && is_whole(box->height, height) && lock_perc <= 0. ? GL_NEAREST : GL_LINEAR;
    glTexParameteri(texture->target, GL_TEXTURE_MIN_FILTER, filter);
    glTexParameteri(texture->target, GL_TEXTURE_MAG_FILTER, filter);

    glUseProgram(shader->shader);

    glUniformMatrix3fv(shader->proj, 1, GL_FALSE, gl_matrix);
    glUniform1i(shader->tex, 0);
    glUniform1f(shader->alpha, alpha);
    glUniform4f(shader->bounds, (box->x + .5) / wlr_texture->width, (box->y + .5) / wlr_texture->height,
            (box->x + box->width - .5) / wlr_texture->width, (box->y + box->height - .5) / wlr_texture->height);
    glUniform2f(shader->taps, u.taps, v.taps);
    glUniform2f(shader->tap_step, u.step / wlr_texture->width, v.step / wlr_texture->height);
    glUniform1f(shader->width, display_box->width);
    glUniform1f(shader->height, display_box->height);
    glUniform1f(shader->padding_l, padding_l);
    glUniform1f(shader->padding_t, padding_t);
    glUniform1f(shader->padding_r, padding_r);
    glUniform1f(shader->padding_b, padding_b);
    glUniform1f(shader->cornerradius, corner_radius);
    glUniform1f(shader->lock_perc, lock_perc);

    GLfloat texcoord[8];
    for(int i=0; i<4; i++){
        struct wlr_fbox corner = { .x = verts[2*i], .y = verts[2*i + 1] };
        wlr_fbox_transform(&corner, &corner, transform, 1., 1.);
        texcoord[2*i] = (box->x + corner.x * box->width) / wlr_texture->width;
        texcoord[2*i + 1] = (box->y + corner.y * box->height) / wlr_texture->height;
    }

    glVertexAttribPointer(shader->pos_attrib, 2, GL_FLOAT, GL_FALSE, 0, verts);
    glVertexAttribPointer(shader->tex_attrib, 2, GL_FLOAT, GL_FALSE, 0,
                          texcoord);

    glEnableVertexAttribArray(shader->pos_attrib);
    glEnableVertexAttribArray(shader->tex_attrib);

    draw_quad(clip);

    glDisableVertexAttribArray(shader->pos_attrib);
    glDisableVertexAttribArray(shader->tex_attrib);

    glBindTexture(texture->target, 0);

    pop_gles2_debug(gles2_renderer);
    return true;
}

static void render_primitive_with_matrix(
    struct wm_renderer *renderer, pixman_region32_t* clip,
    const struct wlr_fbox *box, const float matrix[static 9], float alpha, float corner_radius, float scale, const GLint* params_int, const GLfloat* params_float){

    struct wlr_gles2_renderer *gles2_renderer =
        gles2_get_renderer(renderer->wlr_renderer);

    float gl_matrix[9];
    wlr_matrix_multiply(gl_matrix, renderer->projection, matrix);

    // OpenGL ES 2 requires the glUniformMatrix3fv transpose parameter to be set
    // to GL_FALSE
    matrix_transpose(gl_matrix, gl_matrix);

    push_gles2_debug(gles2_renderer);

    glEnable(GL_BLEND);

    glUseProgram(renderer->primitive_shader_selected->shader);

    glUniformMatrix3fv(renderer->primitive_shader_selected->proj, 1, GL_FALSE, gl_matrix);
    glUniform1f(renderer->primitive_shader_selected->alpha, alpha);
    glUniform1f(renderer->primitive_shader_selected->width, box->width);
    glUniform1f(renderer->primitive_shader_selected->height, box->height);
    glUniform1f(renderer->primitive_shader_selected->cornerradius, corner_radius);
    glUniform1f(renderer->primitive_shader_selected->scale, scale);

    if(renderer->primitive_shader_selected->n_params_int){
        glUniform1iv(renderer->primitive_shader_selected->params_int, renderer->primitive_shader_selected->n_params_int, params_int);
    }
    if(renderer->primitive_shader_selected->n_params_float){
        glUniform1fv(renderer->primitive_shader_selected->params_float, renderer->primitive_shader_selected->n_params_float, params_float);
    }

    glVertexAttribPointer(renderer->primitive_shader_selected->pos_attrib, 2, GL_FLOAT, GL_FALSE, 0, verts);
    /* Some of them do without, in this case it is optimized out */
    bool has_texcoord = renderer->primitive_shader_selected->tex_attrib >= 0;
    if(has_texcoord) glVertexAttribPointer(renderer->primitive_shader_selected->tex_attrib, 2, GL_FLOAT, GL_FALSE, 0, quad_texcoord);
    glEnableVertexAttribArray(renderer->primitive_shader_selected->pos_attrib);
    if(has_texcoord) glEnableVertexAttribArray(renderer->primitive_shader_selected->tex_attrib);

    draw_quad(clip);

    glDisableVertexAttribArray(renderer->primitive_shader_selected->pos_attrib);
    if(has_texcoord) glDisableVertexAttribArray(renderer->primitive_shader_selected->tex_attrib);

    pop_gles2_debug(gles2_renderer);
}

#endif


static bool only_nvidia(void){
    glob_t drivers;
    bool only = !glob("/sys/class/drm/renderD*/device/driver", 0, NULL, &drivers);
    for(size_t i=0; only && i<drivers.gl_pathc; i++){
        char target[PATH_MAX];
        ssize_t length = readlink(drivers.gl_pathv[i], target, sizeof(target) - 1);
        target[length > 0 ? length : 0] = 0;
        const char* name = strrchr(target, '/');
        only = name && !strcmp(name, "/nvidia");
    }
    globfree(&drivers);
    return only;
}

#define NVIDIA_EGL_VENDOR "/usr/share/glvnd/egl_vendor.d/10_nvidia.json"

/* The driver keeps 14 MB for its shader cache, and 10 MB for Mesa if it gets loaded as well */
static const struct { const char* name, *value; } nvidia_env[] = {
    { "__GL_SHADER_DISK_CACHE", "0" },
    { "__EGL_VENDOR_LIBRARY_FILENAMES", NVIDIA_EGL_VENDOR },
};
#define N_NVIDIA_ENV (sizeof(nvidia_env) / sizeof(nvidia_env[0]))

static void set_nvidia_env(bool set[N_NVIDIA_ENV]){
    bool usable = only_nvidia() && !access(NVIDIA_EGL_VENDOR, R_OK) &&
        !getenv("__EGL_VENDOR_LIBRARY_DIRS") && !getenv("WLR_RENDERER_ALLOW_SOFTWARE");
    for(size_t i=0; i<N_NVIDIA_ENV; i++){
        set[i] = usable && !getenv(nvidia_env[i].name);
        if(set[i]) setenv(nvidia_env[i].name, nvidia_env[i].value, true);
    }
}

/* Programs started by the compositor do not inherit it */
static void unset_nvidia_env(const bool set[N_NVIDIA_ENV]){
    for(size_t i=0; i<N_NVIDIA_ENV; i++) if(set[i]) unsetenv(nvidia_env[i].name);
}

#ifdef WM_CUSTOM_RENDERER
static bool compile_shaders(struct wm_renderer* renderer){
    struct wlr_gles2_renderer *gles2_renderer = gles2_get_renderer(renderer->wlr_renderer);
    struct wlr_egl_context prev_ctx;
    bool current = wlr_egl_make_current(gles2_renderer->egl, &prev_ctx);
    if(!current) return false;
    bool success = wm_texture_shaders_init(renderer) && wm_primitive_shaders_init(renderer) && init_quad_shaders(renderer);
    wlr_egl_restore_context(&prev_ctx);
    return success;
}
#endif

#ifdef WM_CUSTOM_RENDERER
static void warm_up(struct wm_renderer* renderer);
#endif

/* In a process of its own, as the memory of the compiler is only returned when it ends */
static void fill_shader_cache(struct wm_renderer* renderer, struct wm_server* server){
    pid_t pid = fork();
    if(pid < 0){
        wlr_log_errno(WLR_ERROR, "Cannot fill the shader cache");
        return;
    }
    if(pid){
        while(waitpid(pid, NULL, 0) < 0 && errno == EINTR);
        return;
    }
    wlr_log_init(WLR_ERROR, NULL);
    wm_shader_cache_record();
    renderer->wlr_renderer = wlr_renderer_autocreate(server->wlr_backend);
    if(!renderer->wlr_renderer || !wlr_renderer_is_gles2(renderer->wlr_renderer)) _exit(1);
#ifdef WM_CUSTOM_RENDERER
    if(!compile_shaders(renderer)) _exit(1);
#endif
    wm_shader_cache_save();
    _exit(0);
}

#define MAX_KEPT_FENCES 131072 // 2 MB
#define MAX_KEPT_FENCES_RELUCTANT (4 * MAX_KEPT_FENCES)

static void make_current(struct wm_renderer* renderer){
    struct wlr_egl* egl = wlr_gles2_renderer_get_egl(renderer->wlr_renderer);
    bool current = eglMakeCurrent(wlr_egl_get_display(egl), EGL_NO_SURFACE, EGL_NO_SURFACE, wlr_egl_get_context(egl));
    assert(current);
}

void wm_renderer_init(struct wm_renderer *renderer, struct wm_server *server) {
    renderer->wm_server = server;

    bool nvidia_env_set[N_NVIDIA_ENV];
    set_nvidia_env(nvidia_env_set);
    const char* requested = getenv("WLR_RENDERER");
    bool cached = !requested || !strcmp(requested, "gles2");
    if(cached && !wm_shader_cache_valid()) fill_shader_cache(renderer, server);
    if(cached && wm_shader_cache_valid()) wm_shader_cache_begin();

    renderer->wlr_renderer = wlr_renderer_autocreate(server->wlr_backend);
    if(!renderer->wlr_renderer && !requested){
        wlr_log(WLR_ERROR, "No usable OpenGL ES driver, drawing with the CPU");
        renderer->wlr_renderer = wlr_pixman_renderer_create();
    }
    assert(renderer->wlr_renderer);

    int drm_fd = wlr_renderer_get_drm_fd(renderer->wlr_renderer);
    wlr_renderer_init_wl_shm(renderer->wlr_renderer, server->wl_display);
    if(drm_fd >= 0 && wlr_renderer_get_texture_formats(renderer->wlr_renderer, WLR_BUFFER_CAP_DMABUF)){
        renderer->linux_dmabuf = wlr_linux_dmabuf_v1_create_with_renderer(server->wl_display, 4, renderer->wlr_renderer);
    }
    if(drm_fd >= 0 && renderer->wlr_renderer->features.timeline && server->wlr_backend->features.timeline){
        renderer->timeline = wlr_drm_syncobj_timeline_create(drm_fd);
    }
    wl_array_init(&renderer->sampled);

    renderer->current = NULL;
    renderer->pass = NULL;
    renderer->mode = wm_config_get_renderer_mode(server->wm_config);

#ifdef WM_CUSTOM_RENDERER

    renderer->n_primitive_shaders = 0;
    renderer->n_texture_shaders = 0;
    renderer->primitive_shaders = NULL;
    renderer->texture_shaders = NULL;
    renderer->texture_shaders_selected = NULL;
    renderer->texture_shaders_plain = NULL;
    renderer->primitive_shader_selected = NULL;

    if(wlr_renderer_is_gles2(renderer->wlr_renderer)){
        renderer->custom_failed = !compile_shaders(renderer);
        if(renderer->custom_failed){
            wlr_log(WLR_ERROR, "Shaders do not work with this driver - neither rounded corners nor blur");
            renderer->mode = WM_RENDERER_WLR;
        }
        renderer->selected_buffer = 0;

        wm_renderer_select_texture_shaders(renderer, "noeffect");
        renderer->texture_shaders_plain = renderer->texture_shaders_selected;
        wm_renderer_select_texture_shaders(renderer, server->wm_config->texture_shaders);
        renderer->primitive_shader_selected = renderer->primitive_shaders;
    }else{
        renderer->mode = WM_RENDERER_WLR;
        wlr_log(WLR_INFO, "Not using GLES2 - custom renderer disabled");
    }
#else
    renderer->mode = WM_RENDERER_WLR;
#endif

    wm_shader_cache_end();
    if(wlr_renderer_is_gles2(renderer->wlr_renderer)){
        /* From now on always current: To release it, as wlroots does after every frame, takes longer than to draw one with NVIDIA */
        make_current(renderer);
        wm_upload_init();
#ifdef WM_CUSTOM_RENDERER
        if(renderer->mode == WM_RENDERER_CUSTOM) warm_up(renderer);
#endif
    }
    unset_nvidia_env(nvidia_env_set);
}

#ifdef WM_CUSTOM_RENDERER
/* For the bound texture. Immutable if possible: Otherwise NVIDIA's driver keeps up to 20 MB mapped */
static bool allocate_texture(GLenum sized, GLenum format, GLenum type, int width, int height){
    int version = 0;
    sscanf((const char*)glGetString(GL_VERSION), "OpenGL ES %d", &version);
    while(glGetError() != GL_NO_ERROR);
    if(version >= 3) glTexStorage2D(GL_TEXTURE_2D, 1, sized, width, height);
    if(version >= 3 && glGetError() == GL_NO_ERROR) return true;
    glTexImage2D(GL_TEXTURE_2D, 0, format, width, height, 0, format, type, NULL);
    return glGetError() == GL_NO_ERROR;
}

static bool create_target(GLuint* framebuffer, GLuint* texture, GLenum sized, GLenum format, GLenum type, int width, int height){
    glGenFramebuffers(1, framebuffer);
    glGenTextures(1, texture);
    glBindTexture(GL_TEXTURE_2D, *texture);
    bool complete = allocate_texture(sized, format, type, width, height);
    glBindTexture(GL_TEXTURE_2D, 0);
    glBindFramebuffer(GL_FRAMEBUFFER, *framebuffer);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, *texture, 0);
    complete = complete && glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    if(!complete){
        glDeleteFramebuffers(1, framebuffer);
        glDeleteTextures(1, texture);
        *framebuffer = *texture = 0;
    }
    return complete;
}

/* NVIDIA's driver finishes a shader when it is used first, which would be some frames of the first animation */
static void warm_up(struct wm_renderer* renderer){
    GLuint framebuffer, target;
    if(!create_target(&framebuffer, &target, GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE, 1, 1)) return;
    glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
    glViewport(0, 0, 1, 1);
    glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);

    pixman_region32_t clip;
    pixman_region32_init_rect(&clip, 0, 0, 1, 1);
    const struct wlr_box box = { .width = 1, .height = 1 };
    const struct wlr_fbox whole = { .width = 1., .height = 1. };
    const float matrix[9] = { 1., 0., 0., 0., 1., 0., 0., 0., 1. };
    const uint32_t formats[] = { DRM_FORMAT_ARGB8888, DRM_FORMAT_XRGB8888 }, pixel = 0;
    const struct wm_renderer_texture_shaders* shaders[] = { renderer->texture_shaders_plain, renderer->texture_shaders_selected };
    for(int i=0; i<2; i++){
        struct wlr_texture* texture = wlr_texture_from_pixels(renderer->wlr_renderer, formats[i], sizeof(pixel), 1, 1, &pixel);
        if(!texture) continue;
        for(int j=0; j<4; j++) render_subtexture_with_matrix(renderer, shaders[j / 2], &clip, j % 2, texture, &whole, WL_OUTPUT_TRANSFORM_NORMAL, matrix, 1., &box, 0., 0., 0., 0., 0., 0.);
        wlr_texture_destroy(texture);
    }
    pixman_region32_fini(&clip);
    glDisable(GL_SCISSOR_TEST);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glDeleteFramebuffers(1, &framebuffer);
    glDeleteTextures(1, &target);
}

/* 10 bits are as large as 8 bits of a texture without alpha, and do not leave steps in smooth areas */
static bool create_smooth_target(GLuint* framebuffer, GLuint* texture, int width, int height){
    return create_target(framebuffer, texture, GL_RGB10_A2, GL_RGBA, GL_UNSIGNED_INT_2_10_10_10_REV, width, height) ||
        create_target(framebuffer, texture, GL_RGB8, GL_RGB, GL_UNSIGNED_BYTE, width, height);
}
#endif

#define PIXMAN_MAX_SIZE 32767

int wm_renderer_max_texture_size(struct wm_renderer* renderer){
    int size = PIXMAN_MAX_SIZE;
#ifdef WM_CUSTOM_RENDERER
    struct wlr_egl_context prev_ctx;
    if(wlr_renderer_is_gles2(renderer->wlr_renderer) && wlr_egl_make_current(gles2_get_renderer(renderer->wlr_renderer)->egl, &prev_ctx)){
        glGetIntegerv(GL_MAX_TEXTURE_SIZE, &size);
        wlr_egl_restore_context(&prev_ctx);
    }
#endif
    return size;
}

#ifdef WM_CUSTOM_RENDERER
bool wm_renderer_buffers_init(struct wm_renderer_buffers* buffers, struct wm_renderer* renderer, int width, int height){
    buffers->width = width;
    buffers->height = height;
    buffers->parent = renderer;
    wlr_log(WLR_DEBUG, "Initialising renderer buffers for output: %dx%d", width, height);

    struct wlr_gles2_renderer *gles2_renderer = gles2_get_renderer(renderer->wlr_renderer);
    struct wlr_egl_context prev_ctx;
    bool current = wlr_egl_make_current(gles2_renderer->egl, &prev_ctx);
    assert(current);

    bool success = create_smooth_target(&buffers->frame_buffer, &buffers->frame_buffer_tex, width, height);
    for(int i=0; i<WM_RENDERER_DOWNSAMPLE_BUFFERS; i++){
        width = fmax(1, width / 2);
        height = fmax(1, height / 2);
        buffers->downsample_buffers_width[i] = width;
        buffers->downsample_buffers_height[i] = height;
        success = create_smooth_target(&buffers->downsample_buffers[i], &buffers->downsample_buffers_tex[i], width, height) && success;
    }

    wlr_egl_restore_context(&prev_ctx);
    return success;
}

void wm_renderer_buffers_destroy(struct wm_renderer_buffers* buffers){
    if(!buffers) return;

    wlr_log(WLR_DEBUG, "Freeing renderer buffers for output: %dx%d", buffers->width, buffers->height);

    struct wlr_gles2_renderer *r = gles2_get_renderer(buffers->parent->wlr_renderer);
    struct wlr_egl_context prev_ctx;
    bool current = wlr_egl_make_current(r->egl, &prev_ctx);
    assert(current);

    glDeleteFramebuffers(1, &buffers->frame_buffer);
    glDeleteTextures(1, &buffers->frame_buffer_tex);

    for(int i=0; i<WM_RENDERER_DOWNSAMPLE_BUFFERS; i++){
        glDeleteFramebuffers(1, &buffers->downsample_buffers[i]);
        glDeleteTextures(1, &buffers->downsample_buffers_tex[i]);
    }

    wlr_egl_restore_context(&prev_ctx);
}

bool wm_renderer_buffers_ensure(struct wm_renderer* renderer, struct wm_output* output){
    if(output->renderer_buffers && output->renderer_buffers->width == output->wlr_output->width && output->renderer_buffers->height == output->wlr_output->height){
        return true;
    }

    if(!output->renderer_buffers){
        output->renderer_buffers = calloc(1, sizeof(struct wm_renderer_buffers));
    }else{
        wm_renderer_buffers_destroy(output->renderer_buffers);
    }
    return wm_renderer_buffers_init(output->renderer_buffers, renderer, output->wlr_output->width, output->wlr_output->height);
}

#endif

unsigned int wm_renderer_first_buffer(const struct wm_renderer* renderer){
#ifdef WM_CUSTOM_RENDERER
    return renderer->mode == WM_RENDERER_CUSTOM && renderer->lut;
#else
    return 0;
#endif
}

#ifdef WM_CUSTOM_RENDERER
static bool init_icc_shader(struct wm_renderer* renderer){
    if(renderer->icc_shader.shader) return true;
    GLuint shader = wm_renderer_link_program(renderer, quad_vertex_icc_src, quad_fragment_icc_src);
    if(!shader) return false;
    renderer->icc_shader.shader = shader;
    renderer->icc_shader.tex = glGetUniformLocation(shader, "tex");
    renderer->icc_shader.lut = glGetUniformLocation(shader, "lut");
    renderer->icc_shader.pos_attrib = glGetAttribLocation(shader, "pos");
    renderer->icc_shader.tex_attrib = glGetAttribLocation(shader, "texcoord");
    return true;
}
#endif

void wm_renderer_load_icc(struct wm_renderer* renderer, struct wm_output* output, const char* path){
#ifdef WM_CUSTOM_RENDERER
    bool usable = wlr_renderer_is_gles2(renderer->wlr_renderer) && !renderer->custom_failed;
    if(path && !usable){
        wlr_log(WLR_ERROR, "Color profiles need the shaders of newm, %s is not used", path);
        path = NULL;
    }
    struct wlr_egl_context prev_ctx;
    if((!path && !output->lut) || !wlr_egl_make_current(gles2_get_renderer(renderer->wlr_renderer)->egl, &prev_ctx)) return;

    glDeleteTextures(1, &output->lut);
    output->lut = 0;
    uint32_t* colors = path ? wm_icc_load(path) : NULL;
    if(colors && init_icc_shader(renderer)){
        glGenTextures(1, &output->lut);
        glBindTexture(GL_TEXTURE_3D, output->lut);
        glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_WRAP_R, GL_CLAMP_TO_EDGE);
        glTexImage3D(GL_TEXTURE_3D, 0, GL_RGB10_A2, WM_ICC_SIZE, WM_ICC_SIZE, WM_ICC_SIZE, 0, GL_RGBA, GL_UNSIGNED_INT_2_10_10_10_REV, colors);
        glBindTexture(GL_TEXTURE_3D, 0);
    }
    free(colors);
    wlr_egl_restore_context(&prev_ctx);
#endif
}

void wm_renderer_finish_output(struct wm_renderer* renderer, struct wm_output* output){
    wm_renderer_load_icc(renderer, output, NULL);
#ifdef WM_CUSTOM_RENDERER
    wm_renderer_buffers_destroy(output->renderer_buffers);
    free(output->renderer_buffers);
    output->renderer_buffers = NULL;
#endif
}

int wm_renderer_init_output(struct wm_renderer* renderer, struct wm_output* output){
    return wlr_output_init_render(output->wlr_output, renderer->wm_server->wlr_allocator,
            renderer->wlr_renderer);
}

void wm_renderer_destroy(struct wm_renderer *renderer) {
    wlr_drm_syncobj_timeline_unref(renderer->timeline);
    wl_array_release(&renderer->sampled);
    wlr_renderer_destroy(renderer->wlr_renderer);
#ifdef WM_CUSTOM_RENDERER
    for(int i=0; i<renderer->n_texture_shaders; i++) free(renderer->texture_shaders[i].name);
    for(int i=0; i<renderer->n_primitive_shaders; i++) free(renderer->primitive_shaders[i].name);
    free(renderer->texture_shaders);
    free(renderer->primitive_shaders);
#endif
}

#ifdef WM_CUSTOM_RENDERER
static void wm_renderer_scissor(struct wm_renderer* renderer, struct wlr_box* box){
    if(box){
        glScissor(box->x, box->y, box->width, box->height);
        glEnable(GL_SCISSOR_TEST);
    }else{
        glDisable(GL_SCISSOR_TEST);
    }
}
#endif

void wm_renderer_to_buffer(struct wm_renderer* renderer, unsigned int buffer){
#ifdef WM_CUSTOM_RENDERER
    if(renderer->mode == WM_RENDERER_CUSTOM){
        if(buffer != 0 && !wm_renderer_buffers_ensure(renderer, renderer->current)){
            wlr_log(WLR_ERROR, "Could not allocate buffers of %dx%d - neither rounded corners nor blur", renderer->current->wlr_output->width, renderer->current->wlr_output->height);
            renderer->custom_failed = true;
            renderer->mode = WM_RENDERER_WLR;
            glBindFramebuffer(GL_FRAMEBUFFER, renderer->output_frame_buffer);
            return;
        }
        if(buffer == 0){
            glBindFramebuffer(GL_FRAMEBUFFER, renderer->output_frame_buffer);
        }else{
            glBindFramebuffer(GL_FRAMEBUFFER, renderer->current->renderer_buffers->frame_buffer);
        }
        renderer->selected_buffer = buffer;
    }
#endif
}

#ifdef WM_CUSTOM_RENDERER
/* Transformed output coordinates -> buffer coordinates */
static void output_matrix(float mat[static 9], struct wlr_output* output){
    int width, height;
    wlr_output_transformed_resolution(output, &width, &height);

    wlr_matrix_identity(mat);
    if(output->transform != WL_OUTPUT_TRANSFORM_NORMAL){
        wlr_matrix_translate(mat, output->width / 2.0, output->height / 2.0);
        wlr_matrix_transform(mat, output->transform);
        wlr_matrix_translate(mat, -width / 2.0, -height / 2.0);
    }
}
#endif

struct wlr_render_pass* wm_renderer_begin_pass(struct wm_renderer* renderer, struct wlr_buffer* buffer){
    return wlr_renderer_begin_buffer_pass(renderer->wlr_renderer, buffer, &(struct wlr_buffer_pass_options){
        .signal_timeline = renderer->timeline,
        .signal_point = renderer->point + 1,
    });
}

bool wm_renderer_release_fences(struct wm_renderer* renderer, bool reluctant){
    uint64_t kept = renderer->point - renderer->released_point;
    if(!renderer->timeline || kept < (reluctant ? MAX_KEPT_FENCES_RELUCTANT : MAX_KEPT_FENCES) || !wlr_renderer_is_gles2(renderer->wlr_renderer)) return false;
    renderer->released_point = renderer->point;
    const char* vendor = (const char*)glGetString(GL_VENDOR);
    if(!vendor || !strstr(vendor, "NVIDIA")) return false;

    EGLDisplay display = wlr_egl_get_display(wlr_gles2_renderer_get_egl(renderer->wlr_renderer));
    eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    eglReleaseThread();
    eglBindAPI(EGL_OPENGL_ES_API);
    make_current(renderer);
    return true;
}

void wm_renderer_sync_surface(struct wm_renderer* renderer, struct wlr_surface* surface, struct wlr_render_texture_options* options){
    struct wlr_linux_drm_syncobj_surface_v1_state* sync = wlr_linux_drm_syncobj_v1_get_surface_state(surface);
    if(!sync) return;
    options->wait_timeline = sync->acquire_timeline;
    options->wait_point = sync->acquire_point;

    struct wlr_linux_drm_syncobj_surface_v1_state** sampled = wl_array_add(&renderer->sampled, sizeof(*sampled));
    if(!sampled) abort();
    *sampled = sync;
}

bool wm_renderer_submit_pass(struct wm_renderer* renderer, struct wlr_render_pass* pass){
    bool success = wlr_render_pass_submit(pass);
    if(success && renderer->timeline){
        renderer->point++;
        /* Only now, as wlroots needs an event source for every point without a fence yet */
        struct wlr_linux_drm_syncobj_surface_v1_state** sampled;
        wl_array_for_each(sampled, &renderer->sampled){
            wlr_linux_drm_syncobj_v1_state_add_release_point(*sampled, renderer->timeline, renderer->point, renderer->wm_server->wl_event_loop);
        }
    }
    renderer->sampled.size = 0;
    return success;
}

/*
 * What a client commits is only applied once its GPU work is done, the one before stays on the screen until then. By itself wlroots
 * only waits for there to be a fence, and everything else on the output would have to wait for the slowest client.
 *
 * Our own timeline is different, all of its fences are to be passed on right away
 */
static bool is_of_client(const struct wlr_drm_syncobj_timeline* timeline, uint32_t flags){
    return timeline != get_wm()->server->wm_renderer->timeline && flags == DRM_SYNCOBJ_WAIT_FLAGS_WAIT_AVAILABLE;
}

bool __real_wlr_drm_syncobj_timeline_check(struct wlr_drm_syncobj_timeline* timeline, uint64_t point, uint32_t flags, bool* ready);
bool __wrap_wlr_drm_syncobj_timeline_check(struct wlr_drm_syncobj_timeline* timeline, uint64_t point, uint32_t flags, bool* ready){
    return __real_wlr_drm_syncobj_timeline_check(timeline, point, is_of_client(timeline, flags) ? DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT : flags, ready);
}

bool __real_wlr_drm_syncobj_timeline_waiter_init(struct wlr_drm_syncobj_timeline_waiter* waiter, struct wlr_drm_syncobj_timeline* timeline, uint64_t point,
        uint32_t flags, struct wl_event_loop* loop, wlr_drm_syncobj_timeline_ready_callback callback);
bool __wrap_wlr_drm_syncobj_timeline_waiter_init(struct wlr_drm_syncobj_timeline_waiter* waiter, struct wlr_drm_syncobj_timeline* timeline, uint64_t point,
        uint32_t flags, struct wl_event_loop* loop, wlr_drm_syncobj_timeline_ready_callback callback){
    return __real_wlr_drm_syncobj_timeline_waiter_init(waiter, timeline, point, is_of_client(timeline, flags) ? 0 : flags, loop, callback);
}

bool wm_renderer_begin(struct wm_renderer *renderer, struct wm_output *output, struct wlr_buffer *buffer, bool displayed) {
    /* If using GLES2, this makes the context current until submit */
    renderer->pass = wm_renderer_begin_pass(renderer, buffer);
    if(!renderer->pass) return false;

    renderer->current = output;

#ifdef WM_CUSTOM_RENDERER
    if(renderer->mode == WM_RENDERER_CUSTOM){
        renderer->output_frame_buffer = wlr_gles2_renderer_get_buffer_fbo(renderer->wlr_renderer, buffer);
        matrix_projection(renderer->projection, buffer->width, buffer->height, WL_OUTPUT_TRANSFORM_FLIPPED_180);
        output_matrix(renderer->output_matrix, output->wlr_output);
        renderer->lut = displayed ? output->lut : 0;
    }
    wm_renderer_to_buffer(renderer, 0);
#endif

    return true;
}

#ifdef WM_CUSTOM_RENDERER
static void blit_framebuffer(struct wm_renderer* renderer, pixman_region32_t* damage){
    GLint pos_attrib = renderer->quad_shader.pos_attrib, tex_attrib = renderer->quad_shader.tex_attrib;
    if(renderer->lut){
        pos_attrib = renderer->icc_shader.pos_attrib;
        tex_attrib = renderer->icc_shader.tex_attrib;
        glUseProgram(renderer->icc_shader.shader);
        glUniform1i(renderer->icc_shader.tex, 0);
        glUniform1i(renderer->icc_shader.lut, 1);
        glActiveTexture(GL_TEXTURE1);
        glBindTexture(GL_TEXTURE_3D, renderer->lut);
    }else{
        glUseProgram(renderer->quad_shader.shader);
        glUniform1i(renderer->quad_shader.tex, 0);
    }
    glDisable(GL_BLEND);

    wm_renderer_to_buffer(renderer, 0);

    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, renderer->current->renderer_buffers->frame_buffer_tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);

    glVertexAttribPointer(pos_attrib, 2, GL_FLOAT, GL_FALSE, 0, quad_verts);
    glVertexAttribPointer(tex_attrib, 2, GL_FLOAT, GL_FALSE, 0, quad_texcoord);

    glEnableVertexAttribArray(pos_attrib);
    glEnableVertexAttribArray(tex_attrib);

    int ow, oh;
    wlr_output_transformed_resolution(renderer->current->wlr_output, &ow, &oh);

    enum wl_output_transform transform =
        wlr_output_transform_invert(renderer->current->wlr_output->transform);

    if(!damage){
        wm_renderer_scissor(renderer, NULL);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    }else{
        int nrects;
        pixman_box32_t *rects = pixman_region32_rectangles(damage, &nrects);
        for (int i = 0; i < nrects; i++) {
            struct wlr_box damage_box = {.x = rects[i].x1,
                                         .y = rects[i].y1,
                                         .width = rects[i].x2 - rects[i].x1,
                                         .height = rects[i].y2 - rects[i].y1};


            wlr_box_transform(&damage_box, &damage_box, transform, ow, oh);
            wm_renderer_scissor(renderer, &damage_box);
            glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        }
    }

    glDisableVertexAttribArray(pos_attrib);
    glDisableVertexAttribArray(tex_attrib);

    glBindTexture(GL_TEXTURE_2D, 0);

}

#endif

bool wm_renderer_end(struct wm_renderer *renderer, pixman_region32_t *damage,
                     struct wm_output *output) {

#ifdef WM_CUSTOM_RENDERER
    if(renderer->mode == WM_RENDERER_CUSTOM){
        if(renderer->selected_buffer == 1){
            blit_framebuffer(renderer, damage);
        }

        /* Hand back to wlroots in the state it set up */
        wm_renderer_scissor(renderer, NULL);
    }
#endif

    pixman_region32_t buffer_damage;
    pixman_region32_init(&buffer_damage);
    region_to_buffer(renderer, &buffer_damage, damage);
    wlr_output_add_software_cursors_to_render_pass(output->wlr_output, renderer->pass, &buffer_damage);
    pixman_region32_fini(&buffer_damage);

    bool success = wm_renderer_submit_pass(renderer, renderer->pass);
    renderer->pass = NULL;
    renderer->current = NULL;

    return success;
}

static void pass_add_texture(struct wm_renderer* renderer, pixman_region32_t* damage, struct wlr_surface* surface, struct wlr_texture* texture,
        struct wlr_fbox* src, struct wlr_box* box, double opacity){
    pixman_region32_t clip;
    init_clip(renderer, &clip, damage, box);

    int width, height;
    wlr_output_transformed_resolution(renderer->current->wlr_output, &width, &height);

    float alpha = opacity;
    struct wlr_render_texture_options options = {
        .texture = texture,
        .src_box = *src,
        .alpha = &alpha,
        .clip = &clip,
        .transform = wlr_output_transform_compose(
            wlr_output_transform_invert(surface ? surface->current.transform : WL_OUTPUT_TRANSFORM_NORMAL), renderer->current->wlr_output->transform),
    };
    wlr_box_transform(&options.dst_box, box,
            wlr_output_transform_invert(renderer->current->wlr_output->transform), width, height);
    if(surface) wm_renderer_sync_surface(renderer, surface, &options);

    wlr_render_pass_add_texture(renderer->pass, &options);
    pixman_region32_fini(&clip);
}

static void pass_add_rect(struct wm_renderer* renderer, pixman_region32_t* damage, struct wlr_box* box,
        const float* color, enum wlr_render_blend_mode blend_mode){
    pixman_region32_t clip;
    init_clip(renderer, &clip, damage, box);

    int width, height;
    wlr_output_transformed_resolution(renderer->current->wlr_output, &width, &height);

    struct wlr_render_rect_options options = {
        .color = { .r = color[0], .g = color[1], .b = color[2], .a = color[3] },
        .clip = &clip,
        .blend_mode = blend_mode,
    };
    wlr_box_transform(&options.box, box,
            wlr_output_transform_invert(renderer->current->wlr_output->transform), width, height);

    wlr_render_pass_add_rect(renderer->pass, &options);
    pixman_region32_fini(&clip);
}

void wm_subtract_corners(pixman_region32_t* region, const struct wlr_box* box, int size){
    pixman_region32_t corners;
    pixman_region32_init(&corners);
    for(int i=0; i<4; i++) pixman_region32_union_rect(&corners, &corners,
            i & 1 ? box->x + box->width - size : box->x, i & 2 ? box->y + box->height - size : box->y, size, size);
    pixman_region32_subtract(region, region, &corners);
    pixman_region32_fini(&corners);
}

#ifdef WM_CUSTOM_RENDERER
/* Clients also tell this about buffers with an alpha channel */
static bool is_opaque(struct wlr_surface* surface, struct wlr_texture* texture){
    if(!surface) return !gles2_get_texture(texture)->has_alpha;
    pixman_box32_t whole = { 0, 0, surface->current.width, surface->current.height };
    return pixman_region32_contains_rectangle(&surface->opaque_region, &whole) == PIXMAN_REGION_IN;
}
#endif

void wm_renderer_render_texture_at(struct wm_renderer *renderer,
                                   pixman_region32_t *damage,
                                   struct wlr_surface* surface,
                                   struct wlr_texture *texture,
                                   struct wlr_box *box, double opacity,
                                   struct wlr_box *mask, double corner_radius,
                                   double lock_perc) {
    if(!pixman_region32_not_empty(damage)) return;

    struct wlr_fbox fbox;
    enum wl_output_transform surface_transform = WL_OUTPUT_TRANSFORM_NORMAL;
    if(surface){
        wlr_surface_get_buffer_source_box(surface, &fbox);
        surface_transform = surface->current.transform;
    }else{
        fbox.x = 0;
        fbox.y = 0;
        fbox.width = texture->width;
        fbox.height = texture->height;
    }

    if(renderer->mode == WM_RENDERER_WLR){
        pass_add_texture(renderer, damage, surface, texture, &fbox, box, opacity);
        return;
    }

#ifdef WM_CUSTOM_RENDERER
    pixman_region32_t clip;
    init_clip(renderer, &clip, damage, box);
    if(pixman_region32_not_empty(&clip)){
        float matrix[9];
        wlr_matrix_project_box(matrix, box, WL_OUTPUT_TRANSFORM_NORMAL, renderer->output_matrix);
        if(surface) wm_renderer_sync_surface(renderer, surface, &(struct wlr_render_texture_options){ 0 });

        /* Most of it is nothing but a copy. Only the corners have to be looked at closely */
        struct wlr_box visible;
        pixman_region32_t inner;
        pixman_region32_init(&inner);
        if(lock_perc <= 0. && wlr_box_intersection(&visible, box, mask)){
            pixman_region32_union_rect(&inner, &inner, visible.x, visible.y, visible.width, visible.height);
            int size = ceil(corner_radius);
            if(size > 0) wm_subtract_corners(&inner, mask, size);
            region_to_buffer(renderer, &inner, &inner);
            pixman_region32_intersect(&inner, &inner, &clip);
            pixman_region32_subtract(&clip, &clip, &inner);
            if(pixman_region32_not_empty(&inner)) render_subtexture_with_matrix(
                renderer, renderer->texture_shaders_plain, &inner, !is_opaque(surface, texture) || opacity < 1., texture, &fbox, surface_transform, matrix, opacity,
                box, 0., 0., 0., 0., 0., 0.);
        }
        pixman_region32_fini(&inner);

        if(pixman_region32_not_empty(&clip)) render_subtexture_with_matrix(
            renderer, renderer->texture_shaders_selected, &clip, true, texture, &fbox, surface_transform, matrix, opacity, box, mask->x - box->x,
            mask->y - box->y, box->x + box->width - mask->x - mask->width,
            box->y + box->height - mask->y - mask->height, corner_radius,
            lock_perc);
    }
    pixman_region32_fini(&clip);
#endif
}

void wm_renderer_render_primitive(struct wm_renderer* renderer,
                                  pixman_region32_t* damage,
                                  struct wlr_box* box,
                                  double opacity, double corner_radius, int* params_int, float* params_float){

    /* Only decorations: Better none at all than in the wrong shape */
    if(renderer->mode == WM_RENDERER_WLR) return;

#ifdef WM_CUSTOM_RENDERER
    pixman_region32_t clip;
    init_clip(renderer, &clip, damage, box);
    if(pixman_region32_not_empty(&clip)){
        float matrix[9];
        wlr_matrix_project_box(matrix, box, WL_OUTPUT_TRANSFORM_NORMAL, renderer->output_matrix);
        struct wlr_fbox fbox = { .width = box->width, .height = box->height };
        render_primitive_with_matrix(
            renderer, &clip, &fbox, matrix, opacity, corner_radius, renderer->current->wlr_output->scale, params_int, params_float);
    }
    pixman_region32_fini(&clip);
#endif
}

#ifdef WM_CUSTOM_RENDERER
/* The last step looks this far, and between two pixels */
static struct wlr_box blurred_pixels(const struct wm_renderer_buffers* buffers, const struct wlr_box* box, int radius){
    double sx = (double)buffers->downsample_buffers_width[0] / buffers->width, sy = (double)buffers->downsample_buffers_height[0] / buffers->height;
    int reach = radius + 2;
    int x0 = fmax(0., floor((box->x - reach) * sx)), y0 = fmax(0., floor((box->y - reach) * sy));
    int x1 = fmin(buffers->downsample_buffers_width[0], ceil((box->x + box->width + reach) * sx));
    int y1 = fmin(buffers->downsample_buffers_height[0], ceil((box->y + box->height + reach) * sy));
    return (struct wlr_box){ x0, y0, x1 > x0 ? x1 - x0 : 0, y1 > y0 ? y1 - y0 : 0 };
}

static void to_buffer_box(struct wm_renderer* renderer, struct wlr_box* box){
    int width, height;
    wlr_output_transformed_resolution(renderer->current->wlr_output, &width, &height);
    wlr_box_transform(box, box, wlr_output_transform_invert(renderer->current->wlr_output->transform), width, height);
}

static void bind_blur_source(GLuint texture){
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, texture);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_MIRRORED_REPEAT);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_MIRRORED_REPEAT);
}

static void begin_upsample(struct wm_renderer* renderer, const GLfloat* texcoord, int radius){
    glUseProgram(renderer->upsample_shader.shader);
    glVertexAttribPointer(renderer->upsample_shader.pos_attrib, 2, GL_FLOAT, GL_FALSE, 0, quad_verts);
    glVertexAttribPointer(renderer->upsample_shader.tex_attrib, 2, GL_FLOAT, GL_FALSE, 0, texcoord);
    glEnableVertexAttribArray(renderer->upsample_shader.pos_attrib);
    glEnableVertexAttribArray(renderer->upsample_shader.tex_attrib);
    glUniform1i(renderer->upsample_shader.tex, 0);
    glUniform1f(renderer->upsample_shader.offset, radius);
}

static void end_upsample(struct wm_renderer* renderer){
    glBindTexture(GL_TEXTURE_2D, 0);
    glDisableVertexAttribArray(renderer->upsample_shader.pos_attrib);
    glDisableVertexAttribArray(renderer->upsample_shader.tex_attrib);
}

/* Only within box, NULL for everything */
static void set_upsample_target(struct wm_renderer* renderer, int width, int height, const struct wlr_box* box, double corner_radius){
    (corner_radius > 0. ? glEnable : glDisable)(GL_BLEND);
    glViewport(0, 0, width, height);
    glUniform1f(renderer->upsample_shader.width, width);
    glUniform1f(renderer->upsample_shader.height, height);
    glUniform1f(renderer->upsample_shader.padding_l, box ? box->x : 0);
    glUniform1f(renderer->upsample_shader.padding_t, box ? box->y : 0);
    glUniform1f(renderer->upsample_shader.padding_r, box ? width - box->x - box->width : 0);
    glUniform1f(renderer->upsample_shader.padding_b, box ? height - box->y - box->height : 0);
    glUniform1f(renderer->upsample_shader.cornerradius, corner_radius);
}

static void draw_from_cache(struct wm_renderer* renderer, pixman_region32_t* region, const struct wm_blur_cache* cache, const struct wlr_box* buffer_box, int radius, double corner_radius){
    const struct wm_renderer_buffers* buffers = renderer->current->renderer_buffers;
    const struct wlr_box* kept = &cache->box;
    float width = buffers->downsample_buffers_width[0], height = buffers->downsample_buffers_height[0];
    float x0 = -kept->x / (float)kept->width, x1 = (width - kept->x) / kept->width;
    float y0 = -kept->y / (float)kept->height, y1 = (height - kept->y) / kept->height;
    const GLfloat texcoord[] = { x1, y0, x0, y0, x1, y1, x0, y1 };

    begin_upsample(renderer, texcoord, radius);
    bind_blur_source(cache->texture);
    set_upsample_target(renderer, buffers->width, buffers->height, buffer_box, corner_radius);
    glUniform2f(renderer->upsample_shader.halfpixel, .5 / buffers->width * width / kept->width, .5 / buffers->height * height / kept->height);

    int nrects;
    pixman_box32_t* rects = pixman_region32_rectangles(region, &nrects);
    for(int i=0; i<nrects; i++){
        struct wlr_box rect = { rects[i].x1, rects[i].y1, rects[i].x2 - rects[i].x1, rects[i].y2 - rects[i].y1 };
        to_buffer_box(renderer, &rect);
        if(!wlr_box_intersection(&rect, &rect, buffer_box)) continue;
        wm_renderer_scissor(renderer, &rect);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    }
    end_upsample(renderer);
}

/* What the last step is about to use */
static void keep_blurred(struct wm_renderer* renderer, const struct wm_blur_cache* cache, const struct wlr_box* rect, int radius){
    const struct wm_renderer_buffers* buffers = renderer->current->renderer_buffers;
    struct wlr_box from = blurred_pixels(buffers, rect, radius);
    if(!wlr_box_intersection(&from, &from, &cache->box)) return;
    glBindFramebuffer(GL_FRAMEBUFFER, buffers->downsample_buffers[0]);
    glBindTexture(GL_TEXTURE_2D, cache->texture);
    glCopyTexSubImage2D(GL_TEXTURE_2D, 0, from.x - cache->box.x, from.y - cache->box.y, from.x, from.y, from.width, from.height);
}

static void downsample(struct wm_renderer* renderer, const struct wlr_box* rect, int radius, int passes){
    const struct wm_renderer_buffers* buffers = renderer->current->renderer_buffers;
    glUseProgram(renderer->downsample_shader.shader);
    glDisable(GL_BLEND);
    glVertexAttribPointer(renderer->downsample_shader.pos_attrib, 2, GL_FLOAT, GL_FALSE, 0, quad_verts);
    glVertexAttribPointer(renderer->downsample_shader.tex_attrib, 2, GL_FLOAT, GL_FALSE, 0, quad_texcoord);
    glEnableVertexAttribArray(renderer->downsample_shader.pos_attrib);
    glEnableVertexAttribArray(renderer->downsample_shader.tex_attrib);
    glUniform1i(renderer->downsample_shader.tex, 0);
    glUniform1f(renderer->downsample_shader.offset, radius);

    for(int i=0; i<passes; i++){
        int width = buffers->downsample_buffers_width[i], height = buffers->downsample_buffers_height[i];
        glViewport(0, 0, width, height);
        wm_renderer_scissor(renderer, &(struct wlr_box){
            .x = rect->x * width / buffers->width,
            .y = rect->y * height / buffers->height,
            .width = rect->width * width / buffers->width,
            .height = rect->height * height / buffers->height
        });
        glBindFramebuffer(GL_FRAMEBUFFER, buffers->downsample_buffers[i]);
        bind_blur_source(i == 0 ? buffers->frame_buffer_tex : buffers->downsample_buffers_tex[i - 1]);
        glUniform2f(renderer->downsample_shader.halfpixel, .5 / width, .5 / height);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    }

    glBindTexture(GL_TEXTURE_2D, 0);
    glDisableVertexAttribArray(renderer->downsample_shader.pos_attrib);
    glDisableVertexAttribArray(renderer->downsample_shader.tex_attrib);
}

/* Up to the first downsample buffer */
static void upsample(struct wm_renderer* renderer, const struct wlr_box* rect, int radius, int passes){
    const struct wm_renderer_buffers* buffers = renderer->current->renderer_buffers;
    for(int i=passes-1; i>0; i--){
        int width = buffers->downsample_buffers_width[i - 1], height = buffers->downsample_buffers_height[i - 1];
        set_upsample_target(renderer, width, height, NULL, 0.);
        wm_renderer_scissor(renderer, &(struct wlr_box){
            .x = rect->x * width / buffers->width,
            .y = rect->y * height / buffers->height,
            .width = rect->width * width / buffers->width,
            .height = rect->height * height / buffers->height
        });
        glBindFramebuffer(GL_FRAMEBUFFER, buffers->downsample_buffers[i - 1]);
        bind_blur_source(buffers->downsample_buffers_tex[i]);
        glUniform2f(renderer->upsample_shader.halfpixel, .5 / width, .5 / height);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    }
}

static struct wlr_box extended(const struct wlr_box* box, int extend){
    return (struct wlr_box){ box->x - extend, box->y - extend, box->width + 2*extend, box->height + 2*extend };
}
#endif

void wm_renderer_apply_blur(struct wm_renderer* renderer, pixman_region32_t* damage, pixman_region32_t* outdated, struct wm_blur_cache* cache,
        int extend_damage, struct wlr_box* box, int radius, int passes, double cornerradius){
    if(renderer->mode != WM_RENDERER_CUSTOM) return;

#ifdef WM_CUSTOM_RENDERER
    if(passes > WM_RENDERER_DOWNSAMPLE_BUFFERS) passes = WM_RENDERER_DOWNSAMPLE_BUFFERS;

    struct wlr_gles2_renderer *gles2_renderer = gles2_get_renderer(renderer->wlr_renderer);
    push_gles2_debug(gles2_renderer);

    struct wlr_box buffer_box = *box;
    to_buffer_box(renderer, &buffer_box);

    /* Around each of many small ones it would be the same pixels over and over */
    int nrects;
    pixman_box32_t *rects = pixman_region32_rectangles(outdated, &nrects);
    bool at_once = nrects > WM_RENDERER_BLUR_RECTS;
    struct wlr_box all;
    if(at_once){
        const pixman_box32_t* extents = pixman_region32_extents(outdated);
        all = (struct wlr_box){ extents->x1, extents->y1, extents->x2 - extents->x1, extents->y2 - extents->y1 };
        to_buffer_box(renderer, &all);
        at_once = wlr_box_intersection(&all, &all, &buffer_box);
        all = extended(&all, extend_damage);
    }
    if(at_once){
        downsample(renderer, &all, radius, passes);
        begin_upsample(renderer, quad_texcoord, radius);
        upsample(renderer, &all, radius, passes);
        end_upsample(renderer);
    }

    /* All of it first, the results are drawn to where it is read from */
    for(int pass=at_once; pass<2; pass++) for(int i=0; i<nrects; i++){
        struct wlr_box rect = { rects[i].x1, rects[i].y1, rects[i].x2 - rects[i].x1, rects[i].y2 - rects[i].y1 };
        to_buffer_box(renderer, &rect);
        if(!wlr_box_intersection(&rect, &rect, &buffer_box)) continue;
        struct wlr_box around = extended(&rect, extend_damage);
        if(pass == 0){
            downsample(renderer, &around, radius, passes);
            continue;
        }

        const struct wm_renderer_buffers* buffers = renderer->current->renderer_buffers;
        begin_upsample(renderer, quad_texcoord, radius);
        if(!at_once) upsample(renderer, &around, radius, passes);
        if(cache) keep_blurred(renderer, cache, &rect, radius);
        set_upsample_target(renderer, buffers->width, buffers->height, &buffer_box, cornerradius);
        wm_renderer_scissor(renderer, &rect);
        wm_renderer_to_buffer(renderer, renderer->selected_buffer);
        bind_blur_source(buffers->downsample_buffers_tex[0]);
        glUniform2f(renderer->upsample_shader.halfpixel, .5 / buffers->width, .5 / buffers->height);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        end_upsample(renderer);
    }

    if(cache){
        pixman_region32_t kept;
        pixman_region32_init(&kept);
        pixman_region32_subtract(&kept, damage, outdated);
        if(pixman_region32_not_empty(&kept)) draw_from_cache(renderer, &kept, cache, &buffer_box, radius, cornerradius);
        pixman_region32_fini(&kept);
    }

    wm_renderer_scissor(renderer, NULL);

    pop_gles2_debug(gles2_renderer);
#endif
}

bool wm_blur_cache_create(struct wm_blur_cache* cache, struct wm_renderer* renderer, const struct wlr_box* box, int radius){
#ifdef WM_CUSTOM_RENDERER
    if(renderer->mode != WM_RENDERER_CUSTOM || radius < 1 || !wm_renderer_buffers_ensure(renderer, renderer->current)) return false;
    struct wlr_box buffer_box = *box;
    to_buffer_box(renderer, &buffer_box);
    cache->box = blurred_pixels(renderer->current->renderer_buffers, &buffer_box, radius);
    /* It is only copied to and read from */
    GLuint frame_buffer = 0;
    bool created = !wlr_box_empty(&cache->box) && create_smooth_target(&frame_buffer, &cache->texture, cache->box.width, cache->box.height);
    glDeleteFramebuffers(1, &frame_buffer);
    wm_renderer_to_buffer(renderer, renderer->selected_buffer);
    return created;
#else
    return false;
#endif
}

void wm_blur_cache_destroy(struct wm_blur_cache* cache, struct wm_renderer* renderer){
#ifdef WM_CUSTOM_RENDERER
    if(!cache->texture) return;
    struct wlr_egl_context prev_ctx;
    if(!wlr_egl_make_current(gles2_get_renderer(renderer->wlr_renderer)->egl, &prev_ctx)) return;
    glDeleteTextures(1, &cache->texture);
    wlr_egl_restore_context(&prev_ctx);
    cache->texture = 0;
#endif
}


void wm_renderer_clear(struct wm_renderer* renderer, pixman_region32_t* damage, float* color){
#ifdef WM_CUSTOM_RENDERER
    if(renderer->mode != WM_RENDERER_WLR){
        int ow, oh;
        wlr_output_transformed_resolution(renderer->current->wlr_output, &ow, &oh);

        struct wlr_box box = {
            .x = 0,
            .y = 0,
            .width = ow,
            .height = oh
        };

        enum wl_output_transform transform =
            wlr_output_transform_invert(renderer->current->wlr_output->transform);

        int nrects;
        pixman_box32_t *rects = pixman_region32_rectangles(damage, &nrects);
        for (int i = 0; i < nrects; i++) {
            struct wlr_box damage_box = {.x = rects[i].x1,
                                         .y = rects[i].y1,
                                         .width = rects[i].x2 - rects[i].x1,
                                         .height = rects[i].y2 - rects[i].y1};
            struct wlr_box inters;
            wlr_box_intersection(&inters, &box, &damage_box);
            if (wlr_box_empty(&inters))
                continue;

            wlr_box_transform(&inters, &inters, transform, ow, oh);
            wm_renderer_scissor(renderer, &inters);

            glClearColor(color[0], color[1], color[2], color[3]);
            glClear(GL_COLOR_BUFFER_BIT);
        }

        return;
    }
#endif

    struct wlr_box box = { .x = 0, .y = 0 };
    wlr_output_transformed_resolution(renderer->current->wlr_output, &box.width, &box.height);
    pass_add_rect(renderer, damage, &box, color, WLR_RENDER_BLEND_MODE_NONE);
}

void wm_renderer_ensure_mode(struct wm_renderer* renderer, enum wm_renderer_mode mode){
    if(mode == WM_RENDERER_WLR){
        wlr_log(WLR_INFO, "Disabling custom renderer");
        renderer->mode = WM_RENDERER_WLR;
    }else{
#ifdef WM_CUSTOM_RENDERER
        if(wlr_renderer_is_gles2(renderer->wlr_renderer) && !renderer->custom_failed){
            wlr_log(WLR_INFO, "Enabling custom renderer");
            renderer->mode = mode;
        }else{
            wlr_log(WLR_INFO, "Not usable - custom renderer disabled");
            renderer->mode = WM_RENDERER_WLR;
        }
#else
        renderer->mode = WM_RENDERER_WLR;
#endif
    }
}

