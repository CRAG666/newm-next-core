#define _POSIX_C_SOURCE 200809L

#include <assert.h>
#include <stdlib.h>
#include <string.h>
#include <wlr/types/wlr_alpha_modifier_v1.h>
#include <wlr/types/wlr_content_type_v1.h>
#include <wlr/types/wlr_drm_lease_v1.h>
#include <wlr/types/wlr_ext_foreign_toplevel_list_v1.h>
#include <wlr/types/wlr_ext_image_capture_source_v1.h>
#include <wlr/types/wlr_ext_image_copy_capture_v1.h>
#include <wlr/types/wlr_fixes.h>
#include <wlr/types/wlr_foreign_toplevel_management_v1.h>
#include <wlr/types/wlr_fractional_scale_v1.h>
#include <wlr/types/wlr_keyboard_shortcuts_inhibit_v1.h>
#include <wlr/types/wlr_output_management_v1.h>
#include <wlr/types/wlr_output_power_management_v1.h>
#include <wlr/types/wlr_security_context_v1.h>
#include <wlr/types/wlr_single_pixel_buffer_v1.h>
#include <wlr/types/wlr_tearing_control_v1.h>
#include <wlr/types/wlr_xdg_foreign_registry.h>
#include <wlr/types/wlr_xdg_foreign_v1.h>
#include <wlr/types/wlr_xdg_foreign_v2.h>
#include <wlr/util/log.h>

#include "wm/wm_config.h"
#include "wm/wm_foreign_toplevel.h"
#include "wm/wm_layout.h"
#include "wm/wm_output.h"
#include "wm/wm_protocols.h"
#include "wm/wm_server.h"
#include "wm/wm_view.h"

static bool filter_global(const struct wl_client* client, const struct wl_global* global, void* data){
    struct wm_protocols* protocols = data;
    for(size_t i=0; i<protocols->n_privileged; i++){
        if(protocols->privileged[i] == global){
            return !wlr_security_context_manager_v1_lookup_client(protocols->security_context_manager, client);
        }
    }
    return true;
}

static void handle_toplevel_capture_request(struct wl_listener* listener, void* data){
    struct wlr_ext_foreign_toplevel_image_capture_source_manager_v1_request* request = data;
    struct wm_foreign_toplevel* toplevel = request->toplevel_handle->data;

    struct wlr_ext_image_capture_source_v1* source = wm_foreign_toplevel_get_capture_source(toplevel);
    if(!source){
        wl_client_post_no_memory(request->client);
        return;
    }
    wlr_ext_foreign_toplevel_image_capture_source_manager_v1_request_accept(request, source);
}

static bool test_output_configuration(struct wlr_output_configuration_v1* config){
    struct wlr_output_configuration_head_v1* head;
    wl_list_for_each(head, &config->heads, link){
        struct wlr_output_state state;
        wlr_output_state_init(&state);
        wlr_output_head_v1_state_apply(&head->state, &state);
        bool success = wlr_output_test_state(head->state.output, &state);
        wlr_output_state_finish(&state);
        if(!success) return false;
    }
    return true;
}

static void handle_output_manager_test(struct wl_listener* listener, void* data){
    struct wlr_output_configuration_v1* config = data;
    if(test_output_configuration(config)){
        wlr_output_configuration_v1_send_succeeded(config);
    }else{
        wlr_output_configuration_v1_send_failed(config);
    }
    wlr_output_configuration_v1_destroy(config);
}

/* The same as if it had been configured that way, i.e. valid until the configuration is reloaded */
static void set_output_config(struct wm_config* wm_config, struct wlr_output_head_v1_state* state){
    struct wm_config_output* output = wm_config_find_output(wm_config, state->output->name);
    if(!output){
        wm_config_add_output(wm_config, state->output->name, 0., 0, 0, 0, 0, 0, WL_OUTPUT_TRANSFORM_NORMAL, false);
        output = wm_config_find_output(wm_config, state->output->name);
    }

    output->disabled = !state->enabled;
    if(!state->enabled) return;

    output->width = state->mode ? state->mode->width : state->custom_mode.width;
    output->height = state->mode ? state->mode->height : state->custom_mode.height;
    output->mHz = state->mode ? state->mode->refresh : state->custom_mode.refresh;
    output->pos_x = state->x;
    output->pos_y = state->y;
    output->scale = state->scale;
    output->transform = state->transform;
}

static void handle_output_manager_apply(struct wl_listener* listener, void* data){
    struct wm_protocols* protocols = wl_container_of(listener, protocols, output_manager_apply);
    struct wlr_output_configuration_v1* config = data;

    if(test_output_configuration(config)){
        struct wlr_output_configuration_head_v1* head;
        wl_list_for_each(head, &config->heads, link){
            set_output_config(protocols->wm_server->wm_config, &head->state);
        }
        wm_layout_reconfigure(protocols->wm_server->wm_layout);
        wlr_output_configuration_v1_send_succeeded(config);
    }else{
        wlr_output_configuration_v1_send_failed(config);
    }
    wlr_output_configuration_v1_destroy(config);
    wm_protocols_layout_change(protocols);
}

static void add_heads(struct wlr_output_configuration_v1* config, struct wm_layout* layout, struct wl_list* outputs){
    struct wm_output* output;
    wl_list_for_each(output, outputs, link){
        struct wlr_output_configuration_head_v1* head = wlr_output_configuration_head_v1_create(config, output->wlr_output);
        if(!head) return;

        struct wlr_box box;
        wlr_output_layout_get_box(layout->wlr_output_layout, output->wlr_output, &box);
        head->state.x = box.x;
        head->state.y = box.y;
    }
}

void wm_protocols_layout_change(struct wm_protocols* protocols){
    struct wm_layout* layout = protocols->wm_server->wm_layout;
    struct wlr_output_configuration_v1* config = wlr_output_configuration_v1_create();
    if(!config) return;

    add_heads(config, layout, &layout->wm_outputs);
    add_heads(config, layout, &layout->wm_outputs_disabled);
    wlr_output_manager_v1_set_configuration(protocols->output_manager, config);
}

static void handle_output_power_set_mode(struct wl_listener* listener, void* data){
    struct wm_protocols* protocols = wl_container_of(listener, protocols, output_power_set_mode);
    struct wlr_output_power_v1_set_mode_event* event = data;

    struct wm_output* output = wm_layout_find_output(protocols->wm_server->wm_layout, -1, event->output);
    if(output) wm_output_set_power(output, event->mode == ZWLR_OUTPUT_POWER_V1_MODE_ON);
}

static void handle_new_shortcuts_inhibitor(struct wl_listener* listener, void* data){
    wlr_keyboard_shortcuts_inhibitor_v1_activate(data);
}

static void handle_drm_lease_request(struct wl_listener* listener, void* data){
    struct wlr_drm_lease_request_v1* request = data;
    if(!wlr_drm_lease_request_v1_grant(request)){
        wlr_log(WLR_ERROR, "Could not grant DRM lease");
        wlr_drm_lease_request_v1_reject(request);
    }
}

void wm_protocols_add_privileged(struct wm_protocols* protocols, const struct wl_global* global){
    assert(protocols->n_privileged < WM_PRIVILEGED_GLOBALS_MAX);
    protocols->privileged[protocols->n_privileged++] = global;
}

void wm_protocols_init(struct wm_protocols* protocols, struct wm_server* server){
    struct wl_display* display = server->wl_display;
    protocols->wm_server = server;

    protocols->security_context_manager = wlr_security_context_manager_v1_create(display);
    wm_protocols_add_privileged(protocols, protocols->security_context_manager->global);
    wl_display_set_global_filter(display, filter_global, protocols);

    wlr_fixes_create(display, 1);
    wlr_alpha_modifier_v1_create(display);
    wlr_single_pixel_buffer_manager_v1_create(display);
    wlr_content_type_manager_v1_create(display, 1);
    wlr_fractional_scale_manager_v1_create(display, 1);

    struct wlr_xdg_foreign_registry* registry = wlr_xdg_foreign_registry_create(display);
    wlr_xdg_foreign_v1_create(display, registry);
    wlr_xdg_foreign_v2_create(display, registry);

    protocols->foreign_toplevel_manager = wlr_foreign_toplevel_manager_v1_create(display);
    wm_protocols_add_privileged(protocols, protocols->foreign_toplevel_manager->global);
    protocols->foreign_toplevel_list = wlr_ext_foreign_toplevel_list_v1_create(display, 1);
    wm_protocols_add_privileged(protocols, protocols->foreign_toplevel_list->global);

    wm_protocols_add_privileged(protocols, wlr_ext_image_copy_capture_manager_v1_create(display, 1)->global);
    wm_protocols_add_privileged(protocols, wlr_ext_output_image_capture_source_manager_v1_create(display, 1)->global);
    struct wlr_ext_foreign_toplevel_image_capture_source_manager_v1* toplevel_capture =
        wlr_ext_foreign_toplevel_image_capture_source_manager_v1_create(display, 1);
    wm_protocols_add_privileged(protocols, toplevel_capture->global);
    protocols->toplevel_capture_request.notify = handle_toplevel_capture_request;
    wl_signal_add(&toplevel_capture->events.new_request, &protocols->toplevel_capture_request);

    protocols->output_manager = wlr_output_manager_v1_create(display);
    wm_protocols_add_privileged(protocols, protocols->output_manager->global);
    protocols->output_manager_apply.notify = handle_output_manager_apply;
    wl_signal_add(&protocols->output_manager->events.apply, &protocols->output_manager_apply);
    protocols->output_manager_test.notify = handle_output_manager_test;
    wl_signal_add(&protocols->output_manager->events.test, &protocols->output_manager_test);

    protocols->output_power_manager = wlr_output_power_manager_v1_create(display);
    wm_protocols_add_privileged(protocols, protocols->output_power_manager->global);
    protocols->output_power_set_mode.notify = handle_output_power_set_mode;
    wl_signal_add(&protocols->output_power_manager->events.set_mode, &protocols->output_power_set_mode);

    protocols->shortcuts_inhibit_manager = wlr_keyboard_shortcuts_inhibit_v1_create(display);
    wm_protocols_add_privileged(protocols, protocols->shortcuts_inhibit_manager->global);
    protocols->new_shortcuts_inhibitor.notify = handle_new_shortcuts_inhibitor;
    wl_signal_add(&protocols->shortcuts_inhibit_manager->events.new_inhibitor, &protocols->new_shortcuts_inhibitor);

    protocols->tearing_control_manager = wlr_tearing_control_manager_v1_create(display, 1);

    protocols->drm_lease_manager = wlr_drm_lease_v1_manager_create(display, server->wlr_backend);
    wl_list_init(&protocols->drm_lease_request.link);
    if(protocols->drm_lease_manager){
        struct wlr_drm_lease_device_v1* device;
        wl_list_for_each(device, &protocols->drm_lease_manager->devices, link){
            wm_protocols_add_privileged(protocols, device->global);
        }
        protocols->drm_lease_request.notify = handle_drm_lease_request;
        wl_signal_add(&protocols->drm_lease_manager->events.request, &protocols->drm_lease_request);
    }
}

void wm_protocols_destroy(struct wm_protocols* protocols){
    wl_list_remove(&protocols->toplevel_capture_request.link);
    wl_list_remove(&protocols->output_manager_apply.link);
    wl_list_remove(&protocols->output_manager_test.link);
    wl_list_remove(&protocols->output_power_set_mode.link);
    wl_list_remove(&protocols->new_shortcuts_inhibitor.link);
    wl_list_remove(&protocols->drm_lease_request.link);
}

bool wm_protocols_lease_output(struct wm_protocols* protocols, struct wlr_output* output){
    if(!output->non_desktop) return false;
    if(protocols->drm_lease_manager) wlr_drm_lease_v1_manager_offer_output(protocols->drm_lease_manager, output);
    return true;
}

bool wm_protocols_shortcuts_inhibited(struct wm_protocols* protocols, struct wlr_seat* seat){
    struct wlr_surface* focused = seat->keyboard_state.focused_surface;
    if(!focused) return false;

    struct wlr_keyboard_shortcuts_inhibitor_v1* inhibitor;
    wl_list_for_each(inhibitor, &protocols->shortcuts_inhibit_manager->inhibitors, link){
        if(inhibitor->active && inhibitor->surface == focused && inhibitor->seat == seat) return true;
    }
    return false;
}

bool wm_protocols_wants_tearing(struct wm_protocols* protocols, struct wlr_surface* surface){
    return wlr_tearing_control_manager_v1_surface_hint_from_surface(protocols->tearing_control_manager, surface) ==
        WP_TEARING_CONTROL_V1_PRESENTATION_HINT_ASYNC;
}
