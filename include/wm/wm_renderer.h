#ifndef WM_RENDERER_H
#define WM_RENDERER_H

#include <stdbool.h>
#include <wlr/types/wlr_compositor.h>
#include <wlr/render/drm_syncobj.h>
#include <wlr/render/wlr_renderer.h>
#include <pixman.h>


#ifdef WM_CUSTOM_RENDERER

struct wm_output;
struct wm_renderer;

#include <GLES3/gl32.h>
struct wm_renderer_texture_shader {
    GLuint shader;

    /* Basic parameters */
    GLint proj;
    GLint tex;
    GLint alpha;
    GLint pos_attrib;
    GLint tex_attrib;

    GLint bounds;
    GLint taps;
    GLint tap_step;
    GLint width;
    GLint height;

    /* Additional parameters */
    GLint padding_l;
    GLint padding_t;
    GLint padding_r;
    GLint padding_b;
    GLint cornerradius;
    GLint lock_perc;
};

struct wm_renderer_texture_shaders {
    char* name;

    struct wm_renderer_texture_shader rgba;
    struct wm_renderer_texture_shader rgbx;
    struct wm_renderer_texture_shader ext;
};

struct wm_renderer_primitive_shader {
    GLuint shader;
    char* name;

    /* Basic parameters */
    GLint proj;
    GLint alpha;
    GLint pos_attrib;
    GLint tex_attrib;

    GLint width;
    GLint height;
    GLint cornerradius;
    GLint scale;

    /* Additional parameters */
    int n_params_int;
    int n_params_float;
    GLint params_float;
    GLint params_int;
};

#define WM_RENDERER_DOWNSAMPLE_BUFFERS 4
#define WM_RENDERER_BLUR_RECTS 4 // From more than those on they are blurred at once

struct wm_renderer_buffers {
    int width;
    int height;
    struct wm_renderer* parent;

    GLuint frame_buffer;
    GLuint frame_buffer_tex;

    GLuint downsample_buffers[WM_RENDERER_DOWNSAMPLE_BUFFERS];
    GLuint downsample_buffers_tex[WM_RENDERER_DOWNSAMPLE_BUFFERS];

    int downsample_buffers_width[WM_RENDERER_DOWNSAMPLE_BUFFERS];
    int downsample_buffers_height[WM_RENDERER_DOWNSAMPLE_BUFFERS];
};

bool wm_renderer_buffers_init(struct wm_renderer_buffers* buffers, struct wm_renderer* renderer, int width, int height);
void wm_renderer_buffers_destroy(struct wm_renderer_buffers* buffers);
bool wm_renderer_buffers_ensure(struct wm_renderer* renderer, struct wm_output* output);

#endif

/* What is behind a window, blurred at half the resolution of the output */
struct wm_blur_cache {
    unsigned int texture;
    struct wlr_box box; // In pixels of the first downsample buffer
};

enum wm_renderer_mode {
    /* Pass all methods to wlr_renderer */
    WM_RENDERER_WLR,

    /* Use own shaders */
    WM_RENDERER_CUSTOM,
};

struct wm_renderer {
    struct wm_server* wm_server;
    struct wlr_renderer* wlr_renderer;

    /* Set in between begin and end */
    struct wm_output* current;
    struct wlr_render_pass* pass;

    struct wlr_linux_dmabuf_v1* linux_dmabuf; // NULL if not supported

    /*
     * Explicit synchronization, NULL if not supported. NVIDIA has no other one: Without, buffers of clients are
     * drawn and outputs display ours before the GPU is done with them. Every pass signals the next point
     */
    struct wlr_drm_syncobj_timeline* timeline;
    uint64_t point;
    uint64_t released_point; // By wm_renderer_release_fences
    struct wl_array sampled; // struct wlr_linux_drm_syncobj_surface_v1_state*, by the current pass

    enum wm_renderer_mode mode;
    bool custom_failed; // Shaders or buffers are not usable, stay with WM_RENDERER_WLR

#ifdef WM_CUSTOM_RENDERER
    int n_texture_shaders;
    struct wm_renderer_texture_shaders* texture_shaders;

    struct {
        GLuint shader;
        GLint tex;
        GLint pos_attrib;
        GLint tex_attrib;
    } quad_shader;
    struct {
        GLuint shader; // 0 as long as no output needs it
        GLint tex;
        GLint lut;
        GLint pos_attrib;
        GLint tex_attrib;
    } icc_shader;
    struct {
        GLuint shader;
        GLint tex;
        GLint pos_attrib;
        GLint tex_attrib;

        GLint halfpixel;
        GLint offset;
    } downsample_shader;
    struct {
        GLuint shader;
        GLint tex;
        GLint pos_attrib;
        GLint tex_attrib;

        GLint halfpixel;
        GLint offset;

        GLint width;
        GLint height;
        GLint padding_l;
        GLint padding_t;
        GLint padding_r;
        GLint padding_b;
        GLint cornerradius;
    } upsample_shader;

    int n_primitive_shaders;
    struct wm_renderer_primitive_shader* primitive_shaders;

    struct wm_renderer_texture_shaders* texture_shaders_selected;
    struct wm_renderer_texture_shaders* texture_shaders_plain; // Without corners
    struct wm_renderer_primitive_shader* primitive_shader_selected;

    unsigned int selected_buffer;

    /* For current output - set by begin */
    GLuint output_frame_buffer;
    GLuint lut; // Colors of the output, 0 for sRGB
    float projection[9]; // buffer -> GL
    float output_matrix[9]; // output -> buffer
#endif
};

void wm_renderer_init(struct wm_renderer *renderer, struct wm_server *server);
void wm_renderer_destroy(struct wm_renderer *renderer);
/* Longest side */
int wm_renderer_max_texture_size(struct wm_renderer* renderer);
int wm_renderer_init_output(struct wm_renderer* renderer, struct wm_output* output);

#ifdef WM_CUSTOM_RENDERER

void wm_renderer_init_texture_shaders(struct wm_renderer* renderer, int n_shaders);
bool wm_renderer_add_texture_shaders(struct wm_renderer* renderer, const char* name,
        const GLchar* vert_src,
        const GLchar* frag_src_rgba,
        const GLchar* frag_src_rgbx,
        const GLchar* frag_src_ext);

void wm_renderer_init_primitive_shaders(struct wm_renderer* renderer, int n_shaders);
bool wm_renderer_add_primitive_shader(struct wm_renderer* renderer, const char* name,
        const GLchar* vert_src, const GLchar* frag_src, int n_params_int, int n_params_float);

#endif

void wm_renderer_select_texture_shaders(struct wm_renderer* renderer, const char* name);
void wm_renderer_select_primitive_shader(struct wm_renderer* renderer, const char* name);
bool wm_renderer_check_primitive_params(struct wm_renderer* renderer, int n_int, int n_float);

void wm_renderer_to_buffer(struct wm_renderer* renderer, unsigned int buffer);
/* Where to draw if nothing is blurred: Colors are corrected on the way from buffer 1 to the output */
unsigned int wm_renderer_first_buffer(const struct wm_renderer* renderer);

/* NULL for sRGB */
void wm_renderer_load_icc(struct wm_renderer* renderer, struct wm_output* output, const char* path);
void wm_renderer_finish_output(struct wm_renderer* renderer, struct wm_output* output);

/* Synchronized with the clients, given that every surface is passed to wm_renderer_sync_surface before it is drawn */
struct wlr_render_pass* wm_renderer_begin_pass(struct wm_renderer* renderer, struct wlr_buffer* buffer);
void wm_renderer_sync_surface(struct wm_renderer* renderer, struct wlr_surface* surface, struct wlr_render_texture_options* options);
bool wm_renderer_submit_pass(struct wm_renderer* renderer, struct wlr_render_pass* pass);
/*
 * NVIDIA's driver keeps 16 bytes of every fence, also once it is destroyed, until the thread is released. Neither another way to
 * create them nor another thread avoids that, and all of OpenGL stands still for up to 0.1 s meanwhile: Not within a pass, and only
 * if nobody would notice. False as long as there are few of them, nothing is done then. More of them are few if it would rather not
 * happen now
 */
bool wm_renderer_release_fences(struct wm_renderer* renderer, bool reluctant);

/* Start rendering to buffer - end needs to be called iff this returns true. Pictures of the screen are not to be in the colors of the panel */
bool wm_renderer_begin(struct wm_renderer *renderer, struct wm_output *output, struct wlr_buffer *buffer, bool displayed);
bool wm_renderer_end(struct wm_renderer *renderer, pixman_region32_t *damage,
                     struct wm_output *output);
void wm_renderer_render_texture_at(struct wm_renderer *renderer,
                                   pixman_region32_t *damage,
                                   struct wlr_surface* surface,
                                   struct wlr_texture *texture,
                                   struct wlr_box *box, double opacity,
                                   struct wlr_box *mask,
                                   double corner_radius, double lock_perc);

/* Squares of this size */
void wm_subtract_corners(pixman_region32_t* region, const struct wlr_box* box, int size);

void wm_renderer_render_primitive(struct wm_renderer* renderer,
                                  pixman_region32_t* damage,
                                  struct wlr_box* box,
                                  double opacity, double corner_radius, int* params_int, float* params_float);

/*
 * Everything from outdated is computed, and kept if there is a cache. The rest of damage comes from the cache, without having to draw
 * what is below
 */
void wm_renderer_apply_blur(struct wm_renderer* renderer,
                            pixman_region32_t* damage,
                            pixman_region32_t* outdated,
                            struct wm_blur_cache* cache,
                            int extend_damage,
                            struct wlr_box* box,
                            int radius,
                            int passes,
                            double cornerradius);

/* While drawing on the output box is part of */
bool wm_blur_cache_create(struct wm_blur_cache* cache, struct wm_renderer* renderer, const struct wlr_box* box, int radius);
void wm_blur_cache_destroy(struct wm_blur_cache* cache, struct wm_renderer* renderer);

void wm_renderer_clear(struct wm_renderer* renderer,
                       pixman_region32_t* damage,
                       float* color);

void wm_renderer_ensure_mode(struct wm_renderer* renderer, enum wm_renderer_mode mode);

#endif
