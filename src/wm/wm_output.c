#define _POSIX_C_SOURCE 200809L

#include "wm/wm_output.h"
#include "wm/wm_config.h"
#include "wm/wm_layout.h"
#include "wm/wm_renderer.h"
#include "wm/wm_server.h"
#include "wm/wm_util.h"
#include "wm/wm_view.h"
#include "wm/wm_widget.h"
#include "wm/wm_seat.h"
#include "wm/wm_cursor.h"
#include "wm/wm_background_effect.h"
#include "wm/wm_composite.h"
#include "wm/wm_ipc.h"
#include "wm/wm_protocols.h"
#include "wm/wm_session_lock.h"
#include <assert.h>
#include <linux/sync_file.h>
#include <math.h>
#include <string.h>
#include <time.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include <wlr/backend.h>
#include <wlr/render/drm_syncobj.h>
#include <wlr/util/log.h>
#include <wlr/util/region.h>
#include <wlr/util/transform.h>
#include <wlr/render/swapchain.h>
#include <wlr/types/wlr_gamma_control_v1.h>
#include <wlr/types/wlr_linux_dmabuf_v1.h>
#include <wlr/types/wlr_linux_drm_syncobj_v1.h>
#include <wlr/types/wlr_presentation_time.h>

/* #define DEBUG_DAMAGE_HIGHLIGHT */
/* #define DEBUG_DAMAGE_RERENDER */

/*
 * Callbacks
 */
static void handle_destroy(struct wl_listener *listener, void *data) {
    wlr_log(WLR_DEBUG, "Output: Destroy");
    struct wm_output *output = wl_container_of(listener, output, destroy);
    wm_output_destroy(output);
}

static void handle_commit(struct wl_listener *listener, void *data) {
    struct wm_output *output = wl_container_of(listener, output, commit);
    struct wlr_output_event_commit *event = data;

    if(!output->disabled && event->state->committed & (WLR_OUTPUT_STATE_MODE | WLR_OUTPUT_STATE_SCALE | WLR_OUTPUT_STATE_TRANSFORM)){
        wm_output_damage_whole(output);
    }
}

static void handle_request_state(struct wl_listener *listener, void *data) {
    wlr_log(WLR_DEBUG, "Output: Request state");
    struct wm_output *output = wl_container_of(listener, output, request_state);
    struct wlr_output_event_request_state *event = data;

    /* E.g. resize of the window if running nested */
    wlr_output_commit_state(output->wlr_output, event->state);
}

static void handle_damage(struct wl_listener *listener, void *data) {
    struct wm_output *output = wl_container_of(listener, output, damage);
    const struct wlr_output_event_damage *event = data;

    /* Software cursors - contrary to its documentation, wlroots provides output coordinates here */
    wm_output_damage(output, event->damage);
}

static void handle_needs_frame(struct wl_listener *listener, void *data) {
    struct wm_output *output = wl_container_of(listener, output, needs_frame);
    wlr_output_schedule_frame(output->wlr_output);
}

static int handle_retry(void *data) {
    struct wm_output *output = data;
    if(output->wlr_output->enabled) wlr_output_schedule_frame(output->wlr_output);
    return 0;
}

static bool is_drm(const struct wm_output* output){
    return wlr_backend_get_drm_fd(output->wlr_output->backend) >= 0;
}

static double to_ms(struct timespec time){
    return time.tv_sec * 1000. + time.tv_nsec / 1000000.;
}

static void forget_fence(struct wm_output* output){
    if(output->late_fence >= 0) close(output->late_fence);
    output->late_fence = -1;
}

/* In ms, 0 if it is not known. Timer queries are not precise with every driver, the kernel knows about the end */
static double drawing_duration(struct wm_output* output){
    struct sync_fence_info fence = { 0 };
    struct sync_file_info file = { .num_fences = 1, .sync_fence_info = (uintptr_t)&fence };
    if(output->late_fence < 0 || ioctl(output->late_fence, SYNC_IOC_FILE_INFO, &file) || fence.status != 1) return 0.;
    return fence.timestamp_ns / 1000000. - output->late_begun;
}

static void handle_present(struct wl_listener *listener, void *data) {
    struct wm_output *output = wl_container_of(listener, output, present);
    const struct wlr_output_event_present* event = data;
    if(!output->low_latency || !event->presented) return;
    wm_late_presented(&output->late, to_ms(event->when), event->refresh / 1000000., drawing_duration(output));
    forget_fence(output);
}

static void apply_gamma(struct wm_output *output, struct wlr_output_state *state) {
    if(!output->gamma_changed) return;
    output->gamma_changed = false;

    struct wlr_gamma_control_v1 *control = wlr_gamma_control_manager_v1_get_control(
            output->wm_server->wlr_gamma_control_manager, output->wlr_output);
    if(!wlr_gamma_control_v1_apply(control, state) || !wlr_output_test_state(output->wlr_output, state)){
        wlr_log(WLR_DEBUG, "Could not apply gamma table");
        state->committed &= ~WLR_OUTPUT_STATE_COLOR_TRANSFORM;
        wlr_gamma_control_v1_send_failed_and_destroy(control);
    }
}

static void apply_tearing(struct wm_output* output, struct wlr_output_state* state){
    output->tearing = false;
    struct wlr_surface* focused = output->wm_server->wm_seat->wlr_seat->keyboard_state.focused_surface;
    if(!focused || !wm_protocols_wants_tearing(output->wm_server->wm_protocols, focused)) return;

    struct wm_view* view = wm_server_view_for_surface(output->wm_server, focused);
    if(!view || !wm_view_is_fullscreen(view) || !wm_content_is_on_output(&view->super, output)) return;

    state->tearing_page_flip = true;
    if(!wlr_output_test_state(output->wlr_output, state)) state->tearing_page_flip = false;
    output->tearing = state->tearing_page_flip;
}

struct layer {
    struct wm_content* content;
    pixman_region32_t opaque; // Everything below is hidden
    pixman_region32_t damage; // To be drawn
    bool covered;
};

/* From the topmost one to the bottom */
/* Behind something opaque nothing is in sight, except for what is about to be blurred next to it */
static void find_layers(struct wm_output* output, struct wm_compose_chain* chain, struct wl_array* layers){
    pixman_region32_t seen;
    int width, height;
    wlr_output_transformed_resolution(output->wlr_output, &width, &height);
    pixman_region32_init_rect(&seen, 0, 0, width, height);
    struct wm_content* content;
    wl_list_for_each(content, &output->wm_server->wm_contents, link){
        if(!wm_content_is_composite(content) && wm_content_get_opacity(content) < 0.0001) continue;
        struct layer* layer = wl_array_add(layers, sizeof(struct layer));
        if(!layer) abort();
        layer->content = content;
        layer->covered = wm_content_is_view(content) && !wm_view_is_uncovered(wm_cast(wm_view, content), output, &seen);
        if(chain && chain->lower && content == &chain->lower->composite->super){
            chain = chain->lower;
            if(pixman_region32_not_empty(&chain->outdated)) pixman_region32_union(&seen, &seen, &chain->damage);
        }
        pixman_region32_init(&layer->damage);
        pixman_region32_init(&layer->opaque);
        wm_content_add_opaque(content, output, &layer->opaque);
        pixman_region32_subtract(&seen, &seen, &layer->opaque);
    }
    pixman_region32_fini(&seen);
}

static void free_layers(struct wl_array* layers){
    struct layer* layer;
    wl_array_for_each(layer, layers){
        pixman_region32_fini(&layer->opaque);
        pixman_region32_fini(&layer->damage);
    }
    wl_array_release(layers);
}

void wm_output_find_in_sight(struct wm_output* output){
    if(!output->wlr_output->enabled || output->wm_server->wm_session_lock->active) return;
    struct wl_array layers;
    wl_array_init(&layers);
    find_layers(output, NULL, &layers);
    struct layer* layer;
    wl_array_for_each(layer, &layers) if(!layer->covered && wm_content_is_view(layer->content)) wm_cast(wm_view, layer->content)->in_sight = true;
    free_layers(&layers);
}

static void render_layers(struct wm_output* output, struct layer* layers, size_t n, pixman_region32_t* damage, bool clear, struct timespec now){
    pixman_region32_t rest;
    pixman_region32_init(&rest);
    pixman_region32_copy(&rest, damage);
    for(size_t i=0; i<n; i++){
        pixman_region32_copy(&layers[i].damage, &rest);
        pixman_region32_subtract(&rest, &rest, &layers[i].opaque);
    }
    if(clear) wm_renderer_clear(output->wm_server->wm_renderer, &rest, (float[]){ 0., 0., 0., 1.});
    pixman_region32_fini(&rest);

    /* Clients which cannot be seen do not get to know about the frame, there is no need to draw another one */
    for(size_t i=n; i-- > 0;) if(!layers[i].covered) wm_content_render(layers[i].content, output, &layers[i].damage, now);
}

static bool render_contents(struct wm_output* output, pixman_region32_t* damage, struct timespec now){
    struct wm_renderer* renderer = output->wm_server->wm_renderer;

    struct wm_compose_chain* chain = wm_compose_chain_from_damage(output->wm_server, output, damage);

    struct wm_compose_chain* last = chain;
    while(last->lower) last = last->lower;

    wm_renderer_to_buffer(renderer, wm_compose_chain_is_outdated(chain) ? 1 : wm_renderer_first_buffer(renderer));

    struct wl_array found;
    wl_array_init(&found);
    find_layers(output, chain, &found);
    struct layer* layers = found.data;
    size_t n = found.size / sizeof(struct layer);

    /* Between two of the composites each */
    size_t end = n;
    for(struct wm_compose_chain* at=last; at; at=at->higher){
        size_t begin = end;
        while(begin > 0 && (!at->composite || layers[begin - 1].content != &at->composite->super)) begin--;
        render_layers(output, layers + begin, end - begin, &at->damage, at == last, now);
        end = begin > 0 ? begin - 1 : 0;
        if(at->composite) wm_compose_chain_apply(at, output);
    }

    free_layers(&found);

    bool success = wm_renderer_end(renderer, &chain->damage, output);
    wm_compose_chain_free(chain);
    return success;
}

static bool render_everything(struct wm_output* output, pixman_region32_t* damage, struct timespec now){
    struct wm_session_lock* session_lock = output->wm_server->wm_session_lock;
    if(!session_lock->active) return render_contents(output, damage, now);
    wm_session_lock_render(session_lock, output, damage, now);
    return wm_renderer_end(output->wm_server->wm_renderer, damage, output);
}

bool wm_output_render_to(struct wm_output* output, struct wlr_buffer* buffer, bool at_rest){
    if(!wm_renderer_begin(output->wm_server->wm_renderer, output, buffer, false)) return false;

    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    int width, height;
    wlr_output_transformed_resolution(output->wlr_output, &width, &height);
    pixman_region32_t everything;
    pixman_region32_init_rect(&everything, 0, 0, width, height);
    output->at_rest = at_rest;
    bool success = render_everything(output, &everything, now);
    output->at_rest = false;
    pixman_region32_fini(&everything);
    return success;
}

/* The one which is all there is to see on the output, pixel by pixel */
static struct wlr_surface* find_scanout(struct wm_output* output, struct wm_content** from){
    struct wm_server* server = output->wm_server;
    if(!wlr_output_is_direct_scanout_allowed(output->wlr_output) || server->wm_session_lock->active) return NULL;
#ifdef WM_CUSTOM_RENDERER
    if(output->lut) return NULL;
#endif

    struct wlr_box screen = { 0 }, clip;
    wlr_output_transformed_resolution(output->wlr_output, &screen.width, &screen.height);
    struct wm_content* content;
    wl_list_for_each(content, &server->wm_contents, link){
        if(wm_content_get_opacity(content) < 0.0001 || !wm_content_get_clip(content, output, &clip)) continue;
        if(!wm_content_is_view(content)) return NULL;
        struct wlr_surface* surface;
        if(!wm_view_is_visible(wm_cast(wm_view, content), output, &surface)) continue;
        *from = content;
        return surface && wlr_box_equal(&clip, &screen) && surface->current.transform == output->wlr_output->transform &&
            surface->buffer->base.width == output->wlr_output->width && surface->buffer->base.height == output->wlr_output->height ? surface : NULL;
    }
    return NULL;
}

/* Tell the client which buffers would be displayed without being drawn */
static void hint_scanout(struct wm_output* output, struct wlr_surface* surface){
    struct wm_renderer* renderer = output->wm_server->wm_renderer;
    struct wlr_linux_dmabuf_feedback_v1 feedback;
    if(!renderer->linux_dmabuf || !is_drm(output) || !wlr_linux_dmabuf_feedback_v1_init_with_options(&feedback, &(struct wlr_linux_dmabuf_feedback_v1_init_options){
        .main_renderer = renderer->wlr_renderer,
        .scanout_primary_output = output->wlr_output
    })) return;
    wlr_linux_dmabuf_v1_set_surface_feedback(renderer->linux_dmabuf, surface, &feedback);
    wlr_linux_dmabuf_feedback_v1_finish(&feedback);
}

#define SCANOUT_RETRY 1000. // ms

static bool scan_out(struct wm_output* output, struct timespec now){
    struct wm_content* content;
    struct wlr_surface* surface = find_scanout(output, &content);
    if(!surface || (surface == output->scanout.refused && msec_diff(now, output->scanout.refused_at) < SCANOUT_RETRY)) return false;

    /* The one of the client itself, if it is still not to be drawn to. The backend remembers buffers */
    struct wlr_buffer* source = surface->buffer->source;
    struct wlr_buffer* buffer = source && source->n_locks > 0 ? source : &surface->buffer->base;
    struct wlr_linux_drm_syncobj_surface_v1_state* sync = wlr_linux_drm_syncobj_v1_get_surface_state(surface);

    struct wlr_output_state state;
    wlr_output_state_init(&state);
    wlr_output_state_set_buffer(&state, buffer);
    wlr_output_state_set_damage(&state, &output->wlr_damage_ring.current);
    if(sync && sync->acquire_timeline && is_drm(output)) wlr_output_state_set_wait_timeline(&state, sync->acquire_timeline, sync->acquire_point);

    bool success = wlr_output_test_state(output->wlr_output, &state);
    if(success){
        apply_gamma(output, &state);
        apply_tearing(output, &state);
        success = wlr_output_commit_state(output->wlr_output, &state);
    }
    wlr_output_state_finish(&state);
    if(!success){
        if(surface != output->scanout.refused) hint_scanout(output, surface);
        output->scanout.refused = surface;
        output->scanout.refused_at = now;
        return false;
    }

    bool same = output->scanout.active && surface == output->scanout.surface && surface->current.seq == output->scanout.seq;
    if(sync && !same) wlr_linux_drm_syncobj_v1_state_signal_release_with_buffer(sync, buffer);
    output->scanout.active = true;
    output->scanout.surface = surface;
    output->scanout.seq = surface->current.seq;
    output->scanout.refused = NULL;

    /* Our own buffers are outdated by this */
    pixman_region32_t nothing;
    pixman_region32_init(&nothing);
    wlr_damage_ring_rotate_buffer(&output->wlr_damage_ring, buffer, &nothing);

    /* Draws nothing, for the client there has been a frame nevertheless */
    wlr_presentation_surface_scanned_out_on_output(surface, output->wlr_output);
    pixman_region32_clear(&nothing);
    wm_content_render(content, output, &nothing, now);
    pixman_region32_fini(&nothing);
    return true;
}

static bool render(struct wm_output *output, struct timespec now) {
    if(scan_out(output, now)) return true;
    output->scanout.active = false;

    struct wm_renderer *renderer = output->wm_server->wm_renderer;

    struct wlr_output_state state;
    wlr_output_state_init(&state);

    if(!wlr_output_configure_primary_swapchain(output->wlr_output, &state, &output->wlr_output->swapchain)){
        wlr_log(WLR_DEBUG, "Configuring swapchain failed");
        wlr_output_state_finish(&state);
        return false;
    }

    struct wlr_buffer *buffer = wlr_swapchain_acquire(output->wlr_output->swapchain);
    if(!buffer){
        wlr_log(WLR_DEBUG, "Acquiring buffer failed");
        wlr_output_state_finish(&state);
        return false;
    }

    /* Begin render */
    if(!wm_renderer_begin(renderer, output, buffer, true)){
        wlr_log(WLR_DEBUG, "Begin render failed");
        wlr_buffer_unlock(buffer);
        wlr_output_state_finish(&state);
        return false;
    }

    /* Damage of this frame (for the backend) */
    wlr_output_state_set_damage(&state, &output->wlr_damage_ring.current);

    /* Damage to be repainted, given the age of the buffer */
    pixman_region32_t damage;
    pixman_region32_init(&damage);
    wlr_damage_ring_rotate_buffer(&output->wlr_damage_ring, buffer, &damage);

#ifdef DEBUG_DAMAGE_RERENDER
    pixman_region32_union_rect(&damage, &damage, 0, 0, buffer->width, buffer->height);
#endif

    /* Everything from here on is in output coordinates */
    wlr_region_transform(&damage, &damage, output->wlr_output->transform, buffer->width, buffer->height);

#ifdef DEBUG_DAMAGE_HIGHLIGHT
    pixman_region32_t whole;
    pixman_region32_init_rect(&whole, 0, 0, INT16_MAX, INT16_MAX);
    wm_renderer_clear(renderer, &whole, (float[]){1, 1, 0, 1});
    pixman_region32_fini(&whole);
    pixman_region32_union_rect(&state.damage, &state.damage, 0, 0, buffer->width, buffer->height);
#endif

    bool success = render_everything(output, &damage, now);
    pixman_region32_fini(&damage);

    /* Commit */
    if(success){
        wlr_output_state_set_buffer(&state, buffer);
        /* Refused by virtual outputs, there is nothing to wait for */
        if(renderer->timeline && is_drm(output)){
            wlr_output_state_set_wait_timeline(&state, renderer->timeline, renderer->point);
        }
        apply_gamma(output, &state);
        apply_tearing(output, &state);
        success = wlr_output_commit_state(output->wlr_output, &state);
        if(success && output->low_latency){
            forget_fence(output);
            output->late_fence = wlr_drm_syncobj_timeline_export_sync_file(renderer->timeline, renderer->point);
            output->late_begun = to_ms(now);
        }
    }

    wlr_buffer_unlock(buffer);
    wlr_output_state_finish(&state);

    return success;
}

static void draw_frame(struct wm_output* output, struct timespec now){

    double diff = msec_diff(now, output->last_frame);
    if(output->expecting_frame &&  output->wlr_output->current_mode && diff > 1.5 * 1000000./output->wlr_output->current_mode->refresh){
        wlr_log(WLR_DEBUG, "Output %d dropped frame (%.2fms)", output->key, diff);
    }

    wm_background_effects_place(output->wm_server->wm_background_effects);
    bool needs_frame = output->wlr_output->needs_frame ||
        pixman_region32_not_empty(&output->wlr_damage_ring.current);
#ifdef DEBUG_DAMAGE_RERENDER
    needs_frame = true;
#endif

    if (needs_frame) {
        DEBUG_PERFORMANCE(render, output->key);
        TIMER_START(render);
        if(!render(output, now)){
            wlr_log(WLR_DEBUG, "Commit frame failed");

            /* Possibly only temporary (e.g. EBUSY from DRM) - repaint everything shortly */
            wlr_damage_ring_add_box(&output->wlr_damage_ring, &(struct wlr_box){
                .width = output->wlr_output->width, .height = output->wlr_output->height });
            wl_event_source_timer_update(output->retry_timer, 16);
        }
        wm_server_note_drawn(output->wm_server);
        TIMER_STOP(render);
        TIMER_PRINT(render);

        /*
         * Synchronous update is best scheduled immediately after frame
         */
        DEBUG_PERFORMANCE(present_frame, output->key);
        wm_server_schedule_update(output->wm_server, output);

        output->expecting_frame = true;
    } else {
        DEBUG_PERFORMANCE(skip_frame, output->key);
        wm_server_schedule_update_without_frame(output->wm_server, output);
        output->expecting_frame = false;
    }

    output->last_frame = now;
}

static int handle_late(void* data){
    struct wm_output* output = data;
    output->late_waiting = false;
    if(output->disabled || !output->wlr_output->enabled) return 0;
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    draw_frame(output, now);
    return 0;
}

static void handle_frame(struct wl_listener *listener, void *data) {
    struct wm_output *output = wl_container_of(listener, output, frame);
    if(output->disabled || !output->wlr_output->enabled || output->late_waiting) return;

    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    if(output->low_latency && !output->tearing && output->wlr_output->adaptive_sync_status != WLR_OUTPUT_ADAPTIVE_SYNC_ENABLED){
        int delay = wm_late_delay(&output->late, to_ms(now));
        if(delay > 0){
            output->late_waiting = !wl_event_source_timer_update(output->late_timer, delay);
            if(output->late_waiting) return;
        }
    }
    draw_frame(output, now);
}

static void configure_late(struct wm_output* output, bool enabled){
    enabled = enabled && is_drm(output);
    if(enabled && !output->wm_server->wm_renderer->timeline){
        wlr_log(WLR_INFO, "Output: Not able to measure how long drawing takes, no low latency");
        enabled = false;
    }
    if(enabled == output->low_latency) return;
    output->low_latency = enabled;
    output->late = (struct wm_late){ 0 };
    forget_fence(output);
}

/*
 * Class implementation
 */

static const char* wm_output_overridden_name = NULL;
void wm_output_override_name(const char* name){
    wm_output_overridden_name = name;
}

struct wlr_output_mode* wm_output_find_mode(struct wlr_output* output, const struct wm_config_output* config){
    struct wlr_output_mode *mode, *best = NULL;
    wl_list_for_each(mode, &output->modes, link){
        if(mode->width != config->width || mode->height != config->height) continue;
        if(!best || (config->mHz ? abs(mode->refresh - config->mHz) < abs(best->refresh - config->mHz) : mode->refresh > best->refresh)) best = mode;
    }
    return best;
}

#define MM_PER_INCH 25.4
#define LAPTOP_DIAGONAL 20. // Larger ones are looked at from further away
#define LAPTOP_DPI 135.
#define DESKTOP_DPI 110.
#define SCALE_STEP .25
#define SCALE_UNIT 120 // Fractional scales are multiples of 1/120, see fractional-scale-v1
#define MIN_LONG_SIDE 800.
#define MIN_SHORT_SIDE 480.
#define MAX_SUPERSAMPLE 4.

/* Some displays tell the aspect ratio instead */
static bool is_physical_size(int width, int height){
    static const int bogus[][2] = { { 160, 90 }, { 160, 100 }, { 16, 9 }, { 16, 10 } };
    for(size_t i=0; i<sizeof(bogus) / sizeof(bogus[0]); i++) if(width == bogus[i][0] && height == bogus[i][1]) return false;
    return width > 0 && height > 0;
}

double wm_output_automatic_scale(int width, int height, int physical_width, int physical_height){
    if(!is_physical_size(physical_width, physical_height)) return 1.;
    double diagonal = hypot(physical_width, physical_height) / MM_PER_INCH;
    double dpi = hypot(width, height) / diagonal;
    double most = fmin(fmax(width, height) / MIN_LONG_SIDE, fmin(width, height) / MIN_SHORT_SIDE);
    double scale = round(dpi / (diagonal < LAPTOP_DIAGONAL ? LAPTOP_DPI : DESKTOP_DPI) / SCALE_STEP) * SCALE_STEP;
    scale = fmax(1., fmin(scale, floor(most / SCALE_STEP) * SCALE_STEP));

    /* The closest one without a remainder */
    int units = round(scale * SCALE_UNIT);
    for(int off=0; off<=SCALE_UNIT / 10; off++) for(int sign=1; sign>=-1; sign-=2){
        int candidate = units + sign * off;
        if(candidate >= SCALE_UNIT && width * SCALE_UNIT % candidate == 0 && height * SCALE_UNIT % candidate == 0) return candidate / (double)SCALE_UNIT;
    }
    return scale;
}

double wm_output_client_scale(const struct wm_output* output){
    return output->wlr_output->scale * output->supersample;
}

static double configure(struct wm_output* output){
    if(output->disabled){
        struct wlr_output_state off;
        wlr_output_state_init(&off);
        wlr_output_state_set_enabled(&off, false);
        wlr_log(WLR_INFO, "Output: Turning off %s", output->wlr_output->name);
        if(output->wlr_output->enabled && !wlr_output_commit_state(output->wlr_output, &off)){
            wlr_log(WLR_INFO, "Output: Could not commit");
        }
        wlr_output_state_finish(&off);
        return 1.;
    }

    struct wm_config_output* config = wm_config_find_output(output->wm_layout->wm_server->wm_config, output->wlr_output->name, output->description);
    int width, height;

    struct wlr_output_state state;
    wlr_output_state_init(&state);

    /* Set mode */
    if (!wl_list_empty(&output->wlr_output->modes)) {
        struct wlr_output_mode* best = config ? wm_output_find_mode(output->wlr_output, config) : NULL;
        if(!best) best = wlr_output_preferred_mode(output->wlr_output);

        width = best->width;
        height = best->height;
        wlr_log(WLR_INFO, "Output: Setting mode: %dx%d(%d)", best->width, best->height, best->refresh);
        wlr_output_state_set_mode(&state, best);
    }else{
        width = config ? config->width : 0;
        height = config ? config->height : 0;
        int mHz = config ? config->mHz : 0;
        if(width <= 0){
            wlr_log(WLR_INFO, "Output: Need to configure width for custom mode - defaulting to 1920");
            width = 1920;
        }
        if(height <= 0){
            wlr_log(WLR_INFO, "Output: Need to configure height for custom mode - defaulting to 1280");
            height = 1280;
        }
        wlr_log(WLR_INFO, "Output: Setting custom mode - %dx%d(%d)", width, height, mHz);
        wlr_output_state_set_custom_mode(&state, width, height, mHz);
    }


    enum wl_output_transform transform = config ? config->transform : WL_OUTPUT_TRANSFORM_NORMAL;
    wlr_output_state_set_transform(&state, transform);

    wlr_output_state_set_enabled(&state, true);

    double scale = config ? config->scale : -1.0;
    if(scale < 0.1) scale = wm_output_automatic_scale(width, height, output->wlr_output->phys_width, output->wlr_output->phys_height);

    wlr_log(WLR_INFO, "Output: Setting scale to %f", scale);
    wlr_output_state_set_scale(&state, scale);

    if(output->wlr_output->adaptive_sync_supported){
        wlr_output_state_set_adaptive_sync_enabled(&state, config && config->adaptive_sync);
        /* Not with every mode */
        if(!wlr_output_test_state(output->wlr_output, &state)) wlr_output_state_set_adaptive_sync_enabled(&state, false);
    }

    if (!wlr_output_commit_state(output->wlr_output, &state)) {
        wlr_log(WLR_INFO, "Output: Could not commit");
    }
    wlr_output_state_finish(&state);

    output->supersample = config && config->supersample > 0. ? fmax(1., fmin(config->supersample, MAX_SUPERSAMPLE)) : 1.;
    configure_late(output, config && config->low_latency);
    const char* icc = config ? config->icc : "";
    if(strcmp(icc, output->icc)){
        snprintf(output->icc, sizeof(output->icc), "%s", icc);
        wm_renderer_load_icc(output->wm_server->wm_renderer, output, *icc ? icc : NULL);
    }

    return scale;
}

bool wm_output_init(struct wm_output *output, struct wm_server *server,
        struct wm_layout *layout, struct wlr_output *out) {
    if(wm_output_overridden_name){
        wlr_output_set_name(out, wm_output_overridden_name);
        wm_output_overridden_name = NULL;
    }
    wlr_log(WLR_INFO, "New output: Use name '%s' or '%s' to configure", output->description, out->name);
    output->wm_server = server;
    output->wm_layout = layout;
    output->wlr_output = out;

    if (!wm_renderer_init_output(server->wm_renderer, output)) {
        wlr_log(WLR_ERROR, "Failed to init output render");
        return false;
    }

    wlr_damage_ring_init(&output->wlr_damage_ring);
    output->retry_timer = wl_event_loop_add_timer(server->wl_event_loop, handle_retry, output);

    output->late_fence = -1;
    output->late_timer = wl_event_loop_add_timer(server->wl_event_loop, handle_late, output);
    output->supersample = 1.;

    double scale = configure(output);

    output->destroy.notify = handle_destroy;
    wl_signal_add(&output->wlr_output->events.destroy, &output->destroy);

    output->commit.notify = handle_commit;
    wl_signal_add(&output->wlr_output->events.commit, &output->commit);

    output->present.notify = handle_present;
    wl_signal_add(&output->wlr_output->events.present, &output->present);

    output->frame.notify = handle_frame;
    wl_signal_add(&output->wlr_output->events.frame, &output->frame);

    output->damage.notify = handle_damage;
    wl_signal_add(&output->wlr_output->events.damage, &output->damage);

    output->needs_frame.notify = handle_needs_frame;
    wl_signal_add(&output->wlr_output->events.needs_frame, &output->needs_frame);

    output->request_state.notify = handle_request_state;
    wl_signal_add(&output->wlr_output->events.request_state, &output->request_state);

    /* Let the cursor know we possibly have a new scale */
    wm_cursor_ensure_loaded_for_scale(server->wm_seat->wm_cursor, scale);

    output->gamma_changed = false;
    output->expecting_frame = false;
    clock_gettime(CLOCK_MONOTONIC, &output->last_frame);

    return true;
}

bool wm_output_damage(struct wm_output* output, const pixman_region32_t* region){
    int width, height;
    wlr_output_transformed_resolution(output->wlr_output, &width, &height);

    pixman_region32_t damage;
    pixman_region32_init(&damage);
    pixman_region32_intersect_rect(&damage, region, 0, 0, width, height);
    if(!pixman_region32_not_empty(&damage)){
        pixman_region32_fini(&damage);
        return false;
    }
    wlr_region_transform(&damage, &damage,
            wlr_output_transform_invert(output->wlr_output->transform), width, height);
    wlr_damage_ring_add(&output->wlr_damage_ring, &damage);
    pixman_region32_fini(&damage);

    wlr_output_schedule_frame(output->wlr_output);
    return true;
}

void wm_output_damage_whole(struct wm_output* output){
    wm_composites_forget(output->wm_server, output);
    wlr_damage_ring_add_box(&output->wlr_damage_ring, &(struct wlr_box){
        .width = output->wlr_output->width, .height = output->wlr_output->height });
    wlr_output_schedule_frame(output->wlr_output);
}

void wm_output_reconfigure(struct wm_output* output){
    double scale = configure(output);
    wm_cursor_ensure_loaded_for_scale(output->wm_layout->wm_server->wm_seat->wm_cursor, scale);
}

void wm_output_set_power(struct wm_output* output, bool on){
    if(output->disabled || output->wlr_output->enabled == on) return;

    struct wlr_output_state state;
    wlr_output_state_init(&state);
    wlr_output_state_set_enabled(&state, on);
    if(!wlr_output_commit_state(output->wlr_output, &state)) wlr_log(WLR_ERROR, "Could not turn %s %s", output->wlr_output->name, on ? "on" : "off");
    wlr_output_state_finish(&state);
    if(on){
        wm_output_damage_whole(output);
        wm_server_set_constant_damage_mode(output->wm_server, 2);
    }else wm_server_note_drawn(output->wm_server); // Clients are out of sight now
    wm_ipc_output_event(output->wm_server);
}

void wm_output_destroy(struct wm_output *output) {
    wl_list_remove(&output->destroy.link);
    wl_list_remove(&output->commit.link);
    wl_list_remove(&output->present.link);
    wl_list_remove(&output->frame.link);
    wl_list_remove(&output->damage.link);
    wl_list_remove(&output->needs_frame.link);
    wl_list_remove(&output->request_state.link);
    wl_event_source_remove(output->retry_timer);
    wl_event_source_remove(output->late_timer);
    configure_late(output, false);
    wl_list_remove(&output->link);
    wm_layout_remove_output(output->wm_layout, output);
    wlr_damage_ring_finish(&output->wlr_damage_ring);

    wm_composites_forget(output->wm_server, output);
    wm_renderer_finish_output(output->wm_server->wm_renderer, output);
    /* Continues with the next output of this name, once the session is active again */
    if(!output->paused_name) wm_layout_free_output(output->wm_layout, output);
}
