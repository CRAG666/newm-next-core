#include <errno.h>
#include <fcntl.h>
#include <json.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <systemd/sd-bus.h>
#include <time.h>
#include <unistd.h>
#include <wlr/util/log.h>

#include "layout.h"

#define AUTH_PATH "/org/newm/Auth/Request/"
#define GESTURE_PATH "/org/newm/Gestures/Gesture/"

struct connection {
    sd_bus* bus; // NULL if there is none
    struct wl_event_source* source;
    struct wl_event_source* timer;
};

struct newm_bus {
    struct newm_layout* layout;
    struct connection session, system;
    int sleep_delay; // While it is open logind waits for us, -1 if not

    /* The latest request of a password, and how it is called */
    sd_bus_slot* request_slot;
    char* request; // JSON
    int request_id;
    char request_path[64];

    struct newm_gesture* gesture;
    sd_bus_slot* gesture_slot;
    sd_bus_track* gesture_owner;
    char gesture_path[64];
    unsigned int n_gestures;
};

/*
 * Event loop
 */
static void close_connection(struct connection* connection){
    if(connection->source) wl_event_source_remove(connection->source);
    if(connection->timer) wl_event_source_remove(connection->timer);
    connection->source = connection->timer = NULL;
    connection->bus = sd_bus_flush_close_unref(connection->bus);
}

static void process(struct connection* connection){
    int status;
    while((status = sd_bus_process(connection->bus, NULL)) > 0);
    if(status < 0){
        wlr_log(WLR_ERROR, "Lost connection to D-Bus: %s", strerror(-status));
        wl_event_source_remove(connection->source);
        wl_event_source_remove(connection->timer);
        connection->source = connection->timer = NULL;
        return;
    }

    int events = sd_bus_get_events(connection->bus);
    wl_event_source_fd_update(connection->source, (events & POLLIN ? WL_EVENT_READABLE : 0) | (events & POLLOUT ? WL_EVENT_WRITABLE : 0));
    uint64_t timeout;
    if(sd_bus_get_timeout(connection->bus, &timeout) < 0 || timeout == UINT64_MAX){
        wl_event_source_timer_update(connection->timer, 0);
        return;
    }
    double left = timeout / 1000. - newm_now() * 1000.;
    wl_event_source_timer_update(connection->timer, left < 1. ? 1 : left + 1.);
}

static int handle_events(int fd, uint32_t mask, void* data){
    process(data);
    return 0;
}

static int handle_timeout(void* data){
    process(data);
    return 0;
}

static bool open_connection(struct newm_bus* bus, struct connection* connection, bool system){
    int status = system ? sd_bus_open_system(&connection->bus) : sd_bus_open_user(&connection->bus);
    if(status < 0){
        wlr_log(WLR_ERROR, "Could not connect to the %s bus: %s", system ? "system" : "session", strerror(-status));
        return false;
    }
    connection->source = wl_event_loop_add_fd(bus->layout->loop, sd_bus_get_fd(connection->bus), WL_EVENT_READABLE, handle_events, connection);
    connection->timer = wl_event_loop_add_timer(bus->layout->loop, handle_timeout, connection);
    return true;
}

/*
 * org.newm.Command
 */
static int handle_call(sd_bus_message* message, void* data, sd_bus_error* error){
    struct newm_bus* bus = data;
    const char* text;
    int status = sd_bus_message_read(message, "s", &text);
    if(status < 0) return status;

    struct json_object* call = json_tokener_parse(text);
    const char* command = json_object_get_string(json_object_object_get(call, "cmd"));
    const char* argument = json_object_get_string(json_object_object_get(call, command && !strcmp(command, "launcher") ? "app" : "arg"));
    char* output = NULL;
    bool ok = newm_layout_command(bus->layout, command ? command : "", argument, &output);
    struct json_object* reply = json_object_new_object();
    json_object_object_add(reply, ok ? "msg" : "exception", output ? json_object_new_string(output) : NULL);
    status = sd_bus_reply_method_return(message, "s", json_object_to_json_string(reply));
    json_object_put(reply);
    json_object_put(call);
    free(output);
    return status;
}

static const sd_bus_vtable command_vtable[] = {
    SD_BUS_VTABLE_START(0),
    SD_BUS_METHOD("Call", "s", "s", handle_call, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_VTABLE_END
};

/*
 * org.newm.Gestures
 */
static void end_gesture(struct newm_bus* bus){
    if(!bus->gesture) return;
    newm_gesture_end(bus->layout, bus->gesture);
    bus->gesture = NULL;
    bus->gesture_slot = sd_bus_slot_unref(bus->gesture_slot);
    bus->gesture_owner = sd_bus_track_unref(bus->gesture_owner);
}

static int handle_gesture_update(sd_bus_message* message, void* data, sd_bus_error* error){
    struct newm_bus* bus = data;
    char** keys = NULL;
    const double* values;
    size_t size;
    int status = sd_bus_message_read_strv(message, &keys);
    if(status >= 0) status = sd_bus_message_read_array(message, 'd', (const void**)&values, &size);
    for(size_t i=0; keys && keys[i]; i++){
        if(status >= 0 && i < size / sizeof(double)){
            if(!strcmp(keys[i], "delta_x")) bus->gesture->delta_x = values[i];
            if(!strcmp(keys[i], "delta_y")) bus->gesture->delta_y = values[i];
            if(!strcmp(keys[i], "delta2_s")) bus->gesture->delta2_s = values[i];
        }
        free(keys[i]);
    }
    free(keys);
    if(status < 0) return status;
    bus->gesture->has_values = true;
    return sd_bus_reply_method_return(message, NULL);
}

static int handle_gesture_terminate(sd_bus_message* message, void* data, sd_bus_error* error){
    end_gesture(data);
    return sd_bus_reply_method_return(message, NULL);
}

static const sd_bus_vtable gesture_vtable[] = {
    SD_BUS_VTABLE_START(0),
    SD_BUS_METHOD("Update", "asad", NULL, handle_gesture_update, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("Terminate", NULL, NULL, handle_gesture_terminate, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_VTABLE_END
};

static int handle_gesture_owner_gone(sd_bus_track* track, void* data){
    end_gesture(data);
    return 0;
}

static int handle_gesture_new(sd_bus_message* message, void* data, sd_bus_error* error){
    struct newm_bus* bus = data;
    const char* kind;
    int status = sd_bus_message_read(message, "s", &kind);
    if(status < 0) return status;

    end_gesture(bus);
    if(conf.gestures_dbus && !newm_layout_is_locked(bus->layout)) bus->gesture = newm_gesture_start(bus->layout, kind);
    if(!bus->gesture) return sd_bus_reply_method_return(message, "s", "");
    snprintf(bus->gesture_path, sizeof(bus->gesture_path), GESTURE_PATH "%u", ++bus->n_gestures);
    sd_bus_add_object_vtable(bus->session.bus, &bus->gesture_slot, bus->gesture_path, "org.newm.Gestures.Gesture", gesture_vtable, bus);
    if(sd_bus_track_new(bus->session.bus, &bus->gesture_owner, handle_gesture_owner_gone, bus) >= 0) sd_bus_track_add_sender(bus->gesture_owner, message);
    return sd_bus_reply_method_return(message, "s", bus->gesture_path);
}

static const sd_bus_vtable gestures_vtable[] = {
    SD_BUS_VTABLE_START(0),
    SD_BUS_METHOD("New", "s", "s", handle_gesture_new, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_VTABLE_END
};

/*
 * org.newm.Auth
 */
static bool is_replied(const struct newm_bus* bus){
    int id;
    return !bus->layout->auth || !newm_auth_request(bus->layout->auth, &id) || id != bus->request_id;
}

static int get_request_property(sd_bus* connection, const char* path, const char* interface, const char* property, sd_bus_message* reply, void* data, sd_bus_error* error){
    const struct newm_bus* bus = data;
    if(!strcmp(property, "Data")) return sd_bus_message_append(reply, "s", bus->request);
    if(!strcmp(property, "Replied")) return sd_bus_message_append(reply, "b", is_replied(bus));
    return sd_bus_message_append(reply, "s", bus->request_path);
}

static int handle_reply(sd_bus_message* message, void* data, sd_bus_error* error){
    struct newm_bus* bus = data;
    const char* text;
    int status = sd_bus_message_read(message, "s", &text);
    if(status < 0) return status;
    struct json_object* reply = json_tokener_parse(text);
    if(reply && !is_replied(bus)) newm_auth_reply(bus->layout->auth, bus->request_id, reply);
    json_object_put(reply);
    return sd_bus_reply_method_return(message, NULL);
}

static const sd_bus_vtable request_vtable[] = {
    SD_BUS_VTABLE_START(0),
    SD_BUS_PROPERTY("Data", "s", get_request_property, 0, 0),
    SD_BUS_PROPERTY("Replied", "b", get_request_property, 0, 0),
    SD_BUS_METHOD("Reply", "s", NULL, handle_reply, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_VTABLE_END
};

static const sd_bus_vtable auth_vtable[] = {
    SD_BUS_VTABLE_START(0),
    SD_BUS_SIGNAL("Request", "s", 0),
    SD_BUS_PROPERTY("Latest", "s", get_request_property, 0, 0),
    SD_BUS_VTABLE_END
};

void newm_bus_auth(struct newm_bus* bus){
    int id;
    struct json_object* request = newm_auth_request(bus->layout->auth, &id);
    if(!bus->session.source || !request || id == bus->request_id) return;
    bus->request_slot = sd_bus_slot_unref(bus->request_slot);
    free(bus->request);
    bus->request = strdup(json_object_to_json_string(request));
    bus->request_id = id;
    snprintf(bus->request_path, sizeof(bus->request_path), AUTH_PATH "%d", id);
    sd_bus_add_object_vtable(bus->session.bus, &bus->request_slot, bus->request_path, "org.newm.Auth.Request", request_vtable, bus);
    sd_bus_emit_signal(bus->session.bus, "/org/newm/Auth", "org.newm.Auth", "Request", "s", bus->request_path);
}

/*
 * logind
 */
static int handle_inhibited(sd_bus_message* message, void* data, sd_bus_error* error){
    struct newm_bus* bus = data;
    int fd;
    if(sd_bus_message_is_method_error(message, NULL)) wlr_log(WLR_ERROR, "Could not delay sleeping: %s", sd_bus_message_get_error(message)->message);
    else if(sd_bus_message_read(message, "h", &fd) >= 0) bus->sleep_delay = fcntl(fd, F_DUPFD_CLOEXEC, 0);
    return 0;
}

static void delay_sleep(struct newm_bus* bus){
    if(bus->sleep_delay >= 0) return;
    sd_bus_call_method_async(bus->system.bus, NULL, "org.freedesktop.login1", "/org/freedesktop/login1", "org.freedesktop.login1.Manager",
            "Inhibit", handle_inhibited, bus, "ssss", "sleep", "newm", "Locking the screen", "delay");
}

void newm_bus_locked(struct newm_bus* bus){
    if(bus->sleep_delay >= 0) close(bus->sleep_delay);
    bus->sleep_delay = -1;
}

static int handle_sleep(sd_bus_message* message, void* data, sd_bus_error* error){
    struct newm_bus* bus = data;
    int sleep;
    if(sd_bus_message_read(message, "b", &sleep) < 0) return 0;
    newm_layout_sleep(bus->layout, sleep);
    if(!sleep) delay_sleep(bus);
    return 0;
}

struct newm_bus* newm_bus_create(struct newm_layout* layout){
    struct newm_bus* bus = calloc(1, sizeof(struct newm_bus));
    if(!bus) abort();
    bus->layout = layout;
    bus->sleep_delay = -1;

    if(open_connection(bus, &bus->session, false)){
        static const char* const names[] = {
            "org.newm.Command", "org.newm.Gestures", "org.newm.Gestures.Gesture", "org.newm.Auth", "org.newm.Auth.Request"
        };
        sd_bus* session = bus->session.bus;
        sd_bus_add_object_vtable(session, NULL, "/org/newm/Command", "org.newm.Command", command_vtable, bus);
        sd_bus_add_object_vtable(session, NULL, "/org/newm/Gestures", "org.newm.Gestures", gestures_vtable, bus);
        sd_bus_add_object_vtable(session, NULL, "/org/newm/Auth", "org.newm.Auth", auth_vtable, bus);
        for(size_t i=0; i<sizeof(names) / sizeof(names[0]); i++) sd_bus_request_name_async(session, NULL, names[i], 0, NULL, NULL);
        process(&bus->session);
    }
    if(open_connection(bus, &bus->system, true)){
        sd_bus_match_signal_async(bus->system.bus, NULL, "org.freedesktop.login1", "/org/freedesktop/login1", "org.freedesktop.login1.Manager",
                "PrepareForSleep", handle_sleep, NULL, bus);
        delay_sleep(bus);
        process(&bus->system);
    }
    return bus;
}

void newm_bus_destroy(struct newm_bus* bus){
    end_gesture(bus);
    newm_bus_locked(bus);
    sd_bus_slot_unref(bus->request_slot);
    close_connection(&bus->session);
    close_connection(&bus->system);
    free(bus->request);
    free(bus);
}
