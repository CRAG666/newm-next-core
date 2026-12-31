#define _POSIX_C_SOURCE 200809L

#include <assert.h>
#include <math.h>
#include <stdlib.h>
#include <wlr/types/wlr_input_method_v2.h>
#include <wlr/types/wlr_output_layout.h>
#include <wlr/types/wlr_text_input_v3.h>
#include <wlr/types/wlr_virtual_keyboard_v1.h>

#include "wm/wm_content.h"
#include "wm/wm_input_method.h"
#include "wm/wm_layout.h"
#include "wm/wm_output.h"
#include "wm/wm_protocols.h"
#include "wm/wm_renderer.h"
#include "wm/wm_seat.h"
#include "wm/wm_server.h"
#include "wm/wm_util.h"
#include "wm/wm_view.h"

/* Above everything else */
#define POPUP_Z_INDEX 1e9

struct wm_text_input {
    struct wl_list link; // wm_input_method::text_inputs
    struct wm_input_method* parent;
    struct wlr_text_input_v3* wlr_text_input;

    struct wl_listener enable;
    struct wl_listener commit;
    struct wl_listener disable;
    struct wl_listener destroy;
};

struct wm_input_method_popup {
    struct wm_content super;
    struct wl_list link; // wm_input_method::popups
    struct wm_input_method* parent;
    struct wlr_input_popup_surface_v2* wlr_popup;

    struct wl_listener commit;
    struct wl_listener unmap;
    struct wl_listener destroy;
};

static struct wm_content_vtable popup_vtable;

static struct wlr_text_input_v3* get_active(struct wm_input_method* input_method){
    struct wm_text_input* text_input;
    wl_list_for_each(text_input, &input_method->text_inputs, link){
        if(text_input->wlr_text_input->focused_surface && text_input->wlr_text_input->current_enabled) return text_input->wlr_text_input;
    }
    return NULL;
}

static void place_popup(struct wm_input_method_popup* popup){
    struct wm_input_method* input_method = popup->parent;
    struct wlr_surface* surface = popup->wlr_popup->surface;
    struct wlr_text_input_v3* text_input = get_active(input_method);
    struct wm_view* view = text_input ? wm_server_view_for_surface(input_method->wm_server, text_input->focused_surface) : NULL;

    int width = 0, height = 0;
    if(view) wm_view_get_size(view, &width, &height);
    if(!surface->mapped || width <= 0 || height <= 0){
        wm_content_set_opacity(&popup->super, 0.);
        return;
    }

    double x, y, w, h;
    wm_content_get_box(&view->super, &x, &y, &w, &h);
    double scale_x = w / width, scale_y = h / height;
    int offset_x, offset_y;
    wm_view_get_offset(view, &offset_x, &offset_y);

    struct wlr_box cursor = { .y = height };
    if(text_input->current.features & WLR_TEXT_INPUT_V3_FEATURE_CURSOR_RECTANGLE) cursor = text_input->current.cursor_rectangle;
    double left = x + (cursor.x - offset_x) * scale_x;
    double top = y + (cursor.y - offset_y) * scale_y;
    double bottom = top + cursor.height * scale_y;

    double popup_w = surface->current.width, popup_h = surface->current.height;
    double popup_x = left, popup_y = bottom;
    struct wlr_output_layout* layout = input_method->wm_server->wm_layout->wlr_output_layout;
    struct wlr_box output;
    wlr_output_layout_get_box(layout, wlr_output_layout_output_at(layout, left, top), &output);
    if(popup_x + popup_w > output.x + output.width) popup_x = fmax(output.x, output.x + output.width - popup_w);
    if(popup_y + popup_h > output.y + output.height && top - popup_h >= output.y) popup_y = top - popup_h;

    wm_content_set_box(&popup->super, popup_x, popup_y, popup_w, popup_h);
    wm_content_set_opacity(&popup->super, 1.);
    wlr_input_popup_surface_v2_send_text_input_rectangle(popup->wlr_popup, &(struct wlr_box){
        .x = left - popup_x, .y = top - popup_y, .width = cursor.width * scale_x, .height = cursor.height * scale_y });
}

static void place_popups(struct wm_input_method* input_method){
    struct wm_input_method_popup* popup;
    wl_list_for_each(popup, &input_method->popups, link) place_popup(popup);
}

static void send_state(struct wm_input_method* input_method, struct wlr_text_input_v3* text_input){
    struct wlr_input_method_v2* wlr_input_method = input_method->wlr_input_method;
    if(text_input->active_features & WLR_TEXT_INPUT_V3_FEATURE_SURROUNDING_TEXT){
        const char* text = text_input->current.surrounding.text;
        wlr_input_method_v2_send_surrounding_text(wlr_input_method, text ? text : "",
                text_input->current.surrounding.cursor, text_input->current.surrounding.anchor);
    }
    wlr_input_method_v2_send_text_change_cause(wlr_input_method, text_input->current.text_change_cause);
    if(text_input->active_features & WLR_TEXT_INPUT_V3_FEATURE_CONTENT_TYPE){
        wlr_input_method_v2_send_content_type(wlr_input_method,
                text_input->current.content_type.hint, text_input->current.content_type.purpose);
    }
    wlr_input_method_v2_send_done(wlr_input_method);
    place_popups(input_method);
}

static void deactivate(struct wm_input_method* input_method, struct wlr_text_input_v3* text_input){
    if(!input_method->wlr_input_method) return;
    wlr_input_method_v2_send_deactivate(input_method->wlr_input_method);
    send_state(input_method, text_input);
}

static void text_input_handle_enable(struct wl_listener* listener, void* data){
    struct wm_text_input* text_input = wl_container_of(listener, text_input, enable);
    if(!text_input->wlr_text_input->focused_surface || !text_input->parent->wlr_input_method) return;
    wlr_input_method_v2_send_activate(text_input->parent->wlr_input_method);
    send_state(text_input->parent, text_input->wlr_text_input);
}

static void text_input_handle_commit(struct wl_listener* listener, void* data){
    struct wm_text_input* text_input = wl_container_of(listener, text_input, commit);
    struct wlr_text_input_v3* wlr_text_input = text_input->wlr_text_input;
    if(!wlr_text_input->focused_surface || !wlr_text_input->current_enabled || !text_input->parent->wlr_input_method) return;
    send_state(text_input->parent, wlr_text_input);
}

static void text_input_handle_disable(struct wl_listener* listener, void* data){
    struct wm_text_input* text_input = wl_container_of(listener, text_input, disable);
    if(text_input->wlr_text_input->focused_surface) deactivate(text_input->parent, text_input->wlr_text_input);
}

static void text_input_handle_destroy(struct wl_listener* listener, void* data){
    struct wm_text_input* text_input = wl_container_of(listener, text_input, destroy);
    if(text_input->wlr_text_input->current_enabled) deactivate(text_input->parent, text_input->wlr_text_input);

    wl_list_remove(&text_input->link);
    wl_list_remove(&text_input->enable.link);
    wl_list_remove(&text_input->commit.link);
    wl_list_remove(&text_input->disable.link);
    wl_list_remove(&text_input->destroy.link);
    free(text_input);
}

static void enter(struct wm_input_method* input_method, struct wlr_text_input_v3* text_input){
    if(!input_method->wlr_input_method || !input_method->focused || text_input->focused_surface) return;
    if(wl_resource_get_client(text_input->resource) != wl_resource_get_client(input_method->focused->resource)) return;
    wlr_text_input_v3_send_enter(text_input, input_method->focused);
}

static void leave(struct wm_input_method* input_method, struct wlr_text_input_v3* text_input){
    if(!text_input->focused_surface) return;
    bool enabled = text_input->current_enabled;
    wlr_text_input_v3_send_leave(text_input);
    if(enabled) deactivate(input_method, text_input);
}

static void handle_new_text_input(struct wl_listener* listener, void* data){
    struct wm_input_method* input_method = wl_container_of(listener, input_method, new_text_input);

    struct wm_text_input* text_input = calloc(1, sizeof(struct wm_text_input));
    assert(text_input);
    text_input->parent = input_method;
    text_input->wlr_text_input = data;
    wl_list_insert(&input_method->text_inputs, &text_input->link);

    text_input->enable.notify = text_input_handle_enable;
    wl_signal_add(&text_input->wlr_text_input->events.enable, &text_input->enable);
    text_input->commit.notify = text_input_handle_commit;
    wl_signal_add(&text_input->wlr_text_input->events.commit, &text_input->commit);
    text_input->disable.notify = text_input_handle_disable;
    wl_signal_add(&text_input->wlr_text_input->events.disable, &text_input->disable);
    text_input->destroy.notify = text_input_handle_destroy;
    wl_signal_add(&text_input->wlr_text_input->events.destroy, &text_input->destroy);

    enter(input_method, text_input->wlr_text_input);
}

static void handle_commit(struct wl_listener* listener, void* data){
    struct wm_input_method* input_method = wl_container_of(listener, input_method, commit);
    struct wlr_text_input_v3* text_input = get_active(input_method);
    if(!text_input) return;

    struct wlr_input_method_v2_state* state = &input_method->wlr_input_method->current;
    if(state->preedit.text){
        wlr_text_input_v3_send_preedit_string(text_input, state->preedit.text, state->preedit.cursor_begin, state->preedit.cursor_end);
    }
    if(state->commit_text) wlr_text_input_v3_send_commit_string(text_input, state->commit_text);
    if(state->delete.before_length || state->delete.after_length){
        wlr_text_input_v3_send_delete_surrounding_text(text_input, state->delete.before_length, state->delete.after_length);
    }
    wlr_text_input_v3_send_done(text_input);
}

static void handle_grab_destroy(struct wl_listener* listener, void* data){
    struct wm_input_method* input_method = wl_container_of(listener, input_method, grab_destroy);
    struct wlr_input_method_keyboard_grab_v2* grab = data;
    wl_list_remove(&input_method->grab_destroy.link);
    wl_list_init(&input_method->grab_destroy.link);

    /* The application has not seen any changes in the meantime */
    if(grab->keyboard) wm_seat_dispatch_modifiers(input_method->wm_server->wm_seat, grab->keyboard);
}

static void handle_grab_keyboard(struct wl_listener* listener, void* data){
    struct wm_input_method* input_method = wl_container_of(listener, input_method, grab_keyboard);
    struct wlr_input_method_keyboard_grab_v2* grab = data;
    wlr_input_method_keyboard_grab_v2_set_keyboard(grab, wlr_seat_get_keyboard(input_method->wm_server->wm_seat->wlr_seat));
    wl_signal_add(&grab->events.destroy, &input_method->grab_destroy);
}

static void popup_handle_commit(struct wl_listener* listener, void* data){
    struct wm_input_method_popup* popup = wl_container_of(listener, popup, commit);
    place_popup(popup);
    wm_layout_damage_from(popup->super.wm_server->wm_layout, &popup->super, NULL);
}

static void popup_handle_unmap(struct wl_listener* listener, void* data){
    struct wm_input_method_popup* popup = wl_container_of(listener, popup, unmap);
    wm_content_set_opacity(&popup->super, 0.);
}

static void popup_handle_destroy(struct wl_listener* listener, void* data){
    struct wm_input_method_popup* popup = wl_container_of(listener, popup, destroy);
    wl_list_remove(&popup->link);
    wl_list_remove(&popup->commit.link);
    wl_list_remove(&popup->unmap.link);
    wl_list_remove(&popup->destroy.link);
    wm_content_destroy(&popup->super);
    free(popup);
}

static void handle_new_popup(struct wl_listener* listener, void* data){
    struct wm_input_method* input_method = wl_container_of(listener, input_method, new_popup);

    struct wm_input_method_popup* popup = calloc(1, sizeof(struct wm_input_method_popup));
    assert(popup);
    popup->parent = input_method;
    popup->wlr_popup = data;
    wm_content_init(&popup->super, input_method->wm_server);
    popup->super.vtable = &popup_vtable;
    wm_content_set_z_index(&popup->super, POPUP_Z_INDEX);
    wl_list_insert(&input_method->popups, &popup->link);

    popup->commit.notify = popup_handle_commit;
    wl_signal_add(&popup->wlr_popup->surface->events.commit, &popup->commit);
    popup->unmap.notify = popup_handle_unmap;
    wl_signal_add(&popup->wlr_popup->surface->events.unmap, &popup->unmap);
    popup->destroy.notify = popup_handle_destroy;
    wl_signal_add(&popup->wlr_popup->events.destroy, &popup->destroy);

    wm_layout_announce_scale(popup->super.wm_server->wm_layout, &popup->super, popup->wlr_popup->surface);
}

struct popup_render_data {
    struct wm_input_method_popup* popup;
    struct wm_output* output;
    pixman_region32_t* damage;
    struct timespec now;
};

static void render_popup_surface(struct wlr_surface* surface, int sx, int sy, void* data){
    struct popup_render_data* rdata = data;
    struct wlr_texture* texture = wlr_surface_get_texture(surface);
    if(!texture) return;

    double scale = rdata->output->wlr_output->scale;
    struct wlr_box box = {
        .x = round((rdata->popup->super.display_x - rdata->output->layout_x + sx) * scale),
        .y = round((rdata->popup->super.display_y - rdata->output->layout_y + sy) * scale),
        .width = round(surface->current.width * scale),
        .height = round(surface->current.height * scale)
    };
    wm_renderer_render_texture_at(rdata->output->wm_server->wm_renderer, rdata->damage, surface, texture, &box, 1., &box, 0.,
            rdata->output->wm_server->lock_perc);
    wlr_surface_send_frame_done(surface, &rdata->now);
}

static void popup_render(struct wm_content* super, struct wm_output* output, pixman_region32_t* damage, struct timespec now){
    struct wm_input_method_popup* popup = wm_cast(wm_input_method_popup, super);
    struct popup_render_data data = { .popup = popup, .output = output, .damage = damage, .now = now };
    if(popup->wlr_popup->surface->mapped) wlr_surface_for_each_surface(popup->wlr_popup->surface, render_popup_surface, &data);
}

static void popup_printf(FILE* file, struct wm_content* super){
    fprintf(file, "wm_input_method_popup (%f, %f - %f, %f)\n", super->display_x, super->display_y, super->display_width, super->display_height);
}

static struct wlr_surface* popup_get_surface(struct wm_content* super){
    return wm_cast(wm_input_method_popup, super)->wlr_popup->surface;
}

static struct wm_content_vtable popup_vtable = {
    .destroy = wm_content_base_destroy,
    .render = popup_render,
    .get_surface = popup_get_surface,
    .printf = popup_printf
};

static void handle_destroy(struct wl_listener* listener, void* data){
    struct wm_input_method* input_method = wl_container_of(listener, input_method, destroy);
    wl_list_remove(&input_method->commit.link);
    wl_list_remove(&input_method->grab_keyboard.link);
    wl_list_remove(&input_method->new_popup.link);
    wl_list_remove(&input_method->destroy.link);
    input_method->wlr_input_method = NULL;

    struct wm_text_input* text_input;
    wl_list_for_each(text_input, &input_method->text_inputs, link) leave(input_method, text_input->wlr_text_input);
}

static void handle_new_input_method(struct wl_listener* listener, void* data){
    struct wm_input_method* input_method = wl_container_of(listener, input_method, new_input_method);
    struct wlr_input_method_v2* wlr_input_method = data;
    if(input_method->wlr_input_method){
        wlr_input_method_v2_send_unavailable(wlr_input_method);
        return;
    }
    input_method->wlr_input_method = wlr_input_method;

    wl_signal_add(&wlr_input_method->events.commit, &input_method->commit);
    wl_signal_add(&wlr_input_method->events.grab_keyboard, &input_method->grab_keyboard);
    wl_signal_add(&wlr_input_method->events.new_popup_surface, &input_method->new_popup);
    wl_signal_add(&wlr_input_method->events.destroy, &input_method->destroy);

    struct wm_text_input* text_input;
    wl_list_for_each(text_input, &input_method->text_inputs, link) enter(input_method, text_input->wlr_text_input);
}

static void handle_focused_destroy(struct wl_listener* listener, void* data){
    struct wm_input_method* input_method = wl_container_of(listener, input_method, focused_destroy);
    wm_input_method_set_focus(input_method, NULL);
}

void wm_input_method_set_focus(struct wm_input_method* input_method, struct wlr_surface* surface){
    if(surface == input_method->focused) return;

    wl_list_remove(&input_method->focused_destroy.link);
    wl_list_init(&input_method->focused_destroy.link);
    input_method->focused = surface;
    if(surface) wl_signal_add(&surface->events.destroy, &input_method->focused_destroy);

    struct wm_text_input* text_input;
    wl_list_for_each(text_input, &input_method->text_inputs, link){
        leave(input_method, text_input->wlr_text_input);
        enter(input_method, text_input->wlr_text_input);
    }
}

/* What the input method itself types must not get back to it */
static struct wlr_input_method_keyboard_grab_v2* get_grab(struct wm_input_method* input_method, struct wlr_keyboard* keyboard){
    if(!input_method->wlr_input_method || !input_method->wlr_input_method->keyboard_grab) return NULL;

    struct wlr_input_method_keyboard_grab_v2* grab = input_method->wlr_input_method->keyboard_grab;
    struct wlr_virtual_keyboard_v1* virtual_keyboard = wlr_input_device_get_virtual_keyboard(&keyboard->base);
    if(virtual_keyboard && wl_resource_get_client(virtual_keyboard->resource) == wl_resource_get_client(grab->resource)) return NULL;
    return grab;
}

bool wm_input_method_handle_key(struct wm_input_method* input_method, struct wlr_keyboard* keyboard, struct wlr_keyboard_key_event* event){
    struct wlr_input_method_keyboard_grab_v2* grab = get_grab(input_method, keyboard);
    if(!grab) return false;
    wlr_input_method_keyboard_grab_v2_set_keyboard(grab, keyboard);
    wlr_input_method_keyboard_grab_v2_send_key(grab, event->time_msec, event->keycode, event->state);
    return true;
}

bool wm_input_method_handle_modifiers(struct wm_input_method* input_method, struct wlr_keyboard* keyboard){
    struct wlr_input_method_keyboard_grab_v2* grab = get_grab(input_method, keyboard);
    if(!grab) return false;
    wlr_input_method_keyboard_grab_v2_set_keyboard(grab, keyboard);
    wlr_input_method_keyboard_grab_v2_send_modifiers(grab, &keyboard->modifiers);
    return true;
}

void wm_input_method_init(struct wm_input_method* input_method, struct wm_server* server){
    input_method->wm_server = server;
    wl_list_init(&input_method->text_inputs);
    wl_list_init(&input_method->popups);

    struct wlr_text_input_manager_v3* text_input_manager = wlr_text_input_manager_v3_create(server->wl_display);
    struct wlr_input_method_manager_v2* input_method_manager = wlr_input_method_manager_v2_create(server->wl_display);
    assert(text_input_manager && input_method_manager);
    wm_protocols_add_privileged(server->wm_protocols, input_method_manager->global);

    input_method->new_text_input.notify = handle_new_text_input;
    wl_signal_add(&text_input_manager->events.new_text_input, &input_method->new_text_input);
    input_method->new_input_method.notify = handle_new_input_method;
    wl_signal_add(&input_method_manager->events.new_input_method, &input_method->new_input_method);

    input_method->commit.notify = handle_commit;
    input_method->grab_keyboard.notify = handle_grab_keyboard;
    input_method->new_popup.notify = handle_new_popup;
    input_method->destroy.notify = handle_destroy;
    input_method->grab_destroy.notify = handle_grab_destroy;
    wl_list_init(&input_method->grab_destroy.link);
    input_method->focused_destroy.notify = handle_focused_destroy;
    wl_list_init(&input_method->focused_destroy.link);
}

void wm_input_method_destroy(struct wm_input_method* input_method){
    wl_list_remove(&input_method->new_text_input.link);
    wl_list_remove(&input_method->new_input_method.link);
    wl_list_remove(&input_method->focused_destroy.link);
}
