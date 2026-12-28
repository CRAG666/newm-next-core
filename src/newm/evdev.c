#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/input.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include <wlr/util/log.h>

#include "layout.h"
#include "minmax.h"

/*
 * Gestures read directly from the touchpad, needs access to /dev/input. The position of each finger is known here, libinput only
 * tells about movements.
 */
#define INPUT_DIR "/dev/input"
#define MAX_SLOTS 10
#define UPGRADE_SEC .2 // Time to put down more fingers

struct touch {
    int id; // -1 if there is none
    double x, y;
};

struct touchpad {
    struct wl_list link; // newm_evdev::touchpads
    struct newm_evdev* evdev;
    char name[NAME_MAX + 1];
    int fd;
    struct wl_event_source* source;

    struct input_absinfo abs_x, abs_y;
    int n_slots, slot;
    struct touch slots[MAX_SLOTS];
    int n_touches; // There may be more of them than slots

    struct {
        int fingers; // 0 for none
        bool pending; // Did not move enough yet
        struct newm_gesture* captured;
        double started;
        struct touch last[MAX_SLOTS];
        double x, y, d2s, dist, scale;
        double offset_x, offset_y, offset_2s;
    } gesture;
};

struct newm_evdev {
    struct newm_layout* layout;
    struct wl_list touchpads; // touchpad::link
    int inotify_fd;
    struct wl_event_source* source;
};

static void end_gesture(struct touchpad* touchpad){
    struct newm_gesture* captured = touchpad->gesture.captured;
    memset(&touchpad->gesture, 0, sizeof(touchpad->gesture));
    if(captured) newm_gesture_end(touchpad->evdev->layout, captured);
}

static int center(const struct touchpad* touchpad, double* x, double* y, double* dist){
    int n = 0;
    double min_x = 1., max_x = 0., min_y = 1., max_y = 0.;
    *x = *y = 0.;
    for(int i=0; i<touchpad->n_slots; i++){
        const struct touch* touch = &touchpad->slots[i];
        if(touch->id < 0) continue;
        *x += touch->x;
        *y += touch->y;
        min_x = min(min_x, touch->x);
        max_x = max(max_x, touch->x);
        min_y = min(min_y, touch->y);
        max_y = max(max_y, touch->y);
        n++;
    }
    if(n){
        *x /= n;
        *y /= n;
    }
    *dist = max(conf.two_finger_min_dist, hypot(max_x - min_x, max_y - min_y));
    return n;
}

static void begin_gesture(struct touchpad* touchpad){
    memset(&touchpad->gesture, 0, sizeof(touchpad->gesture));
    if(touchpad->n_touches < 1) return;
    touchpad->gesture.fingers = touchpad->n_touches;
    touchpad->gesture.pending = true;
    touchpad->gesture.started = newm_now();
    memcpy(touchpad->gesture.last, touchpad->slots, sizeof(touchpad->slots));
    double x, y;
    center(touchpad, &x, &y, &touchpad->gesture.dist);
}

/* Sum of the movements of all fingers which are still the same ones, returns false if the gesture is over */
static bool follow(struct touchpad* touchpad){
    int fingers = touchpad->gesture.fingers;
    if(fingers <= 2){
        if(touchpad->n_touches != fingers) return false;
    }else{
        if(touchpad->n_touches > fingers && newm_now() - touchpad->gesture.started < UPGRADE_SEC) return false;
        if(touchpad->n_touches == 0) return false;
    }

    double dx = 0., dy = 0., d2s = 0.;
    for(int i=0; i<touchpad->n_slots; i++){
        const struct touch* now = &touchpad->slots[i], *last = &touchpad->gesture.last[i];
        if(now->id < 0 || now->id != last->id) continue;
        dx += now->x - last->x;
        dy += now->y - last->y;
        d2s += pow(now->x - last->x, 2.) + pow(now->y - last->y, 2.);
    }
    touchpad->gesture.x += dx / fingers;
    touchpad->gesture.y += dy / fingers;
    touchpad->gesture.d2s += d2s / fingers;
    double x, y, dist;
    if(fingers == 2 && center(touchpad, &x, &y, &dist) == 2) touchpad->gesture.scale = dist / touchpad->gesture.dist - 1.;
    memcpy(touchpad->gesture.last, touchpad->slots, sizeof(touchpad->slots));
    return true;
}

static void synchronize(struct touchpad* touchpad){
    int used = 0;
    for(int i=0; i<touchpad->n_slots; i++) used += touchpad->slots[i].id >= 0;
    if(!used) touchpad->n_touches = 0;
    /* Too early, the slots are yet to come */
    if(touchpad->n_touches >= touchpad->n_slots && used < touchpad->n_slots) return;

    if(touchpad->gesture.fingers && !follow(touchpad)) end_gesture(touchpad);
    if(!touchpad->gesture.fingers){
        begin_gesture(touchpad);
        return;
    }

    double threshold = conf.validate_threshold;
    if(touchpad->gesture.pending){
        if(fabs(touchpad->gesture.x) <= threshold && fabs(touchpad->gesture.y) <= threshold && fabs(touchpad->gesture.scale) <= threshold &&
                (touchpad->gesture.fingers < 3 || touchpad->gesture.d2s <= threshold * threshold)) return;
        touchpad->gesture.pending = false;
        touchpad->gesture.offset_x = touchpad->gesture.x;
        touchpad->gesture.offset_y = touchpad->gesture.y;
        touchpad->gesture.offset_2s = touchpad->gesture.d2s;

        char kind[16];
        snprintf(kind, sizeof(kind), touchpad->gesture.fingers > 1 ? "swipe-%d" : "move-%d", touchpad->gesture.fingers);
        touchpad->gesture.captured = newm_gesture_start(touchpad->evdev->layout, kind);
    }
    struct newm_gesture* captured = touchpad->gesture.captured;
    if(!captured) return;
    captured->delta_x = touchpad->gesture.x - touchpad->gesture.offset_x;
    captured->delta_y = touchpad->gesture.y - touchpad->gesture.offset_y;
    captured->delta2_s = touchpad->gesture.d2s - touchpad->gesture.offset_2s;
    captured->has_values = true;
}

static double normalize(const struct input_absinfo* info, int value){
    return (value - info->minimum) / (double)(info->maximum - info->minimum);
}

static void handle_event(struct touchpad* touchpad, const struct input_event* event){
    if(event->type == EV_SYN){
        if(event->code == SYN_REPORT) synchronize(touchpad);
        return;
    }
    if(event->type == EV_KEY && event->value == 1){
        switch(event->code){
        case BTN_TOOL_FINGER: touchpad->n_touches = 1; break;
        case BTN_TOOL_DOUBLETAP: touchpad->n_touches = 2; break;
        case BTN_TOOL_TRIPLETAP: touchpad->n_touches = 3; break;
        case BTN_TOOL_QUADTAP: touchpad->n_touches = 4; break;
        case BTN_TOOL_QUINTTAP: touchpad->n_touches = 5; break;
        }
        return;
    }
    if(event->type != EV_ABS) return;
    if(event->code == ABS_MT_SLOT){
        touchpad->slot = event->value;
        return;
    }
    if(touchpad->slot < 0 || touchpad->slot >= touchpad->n_slots) return;
    struct touch* touch = &touchpad->slots[touchpad->slot];
    if(event->code == ABS_MT_TRACKING_ID) touch->id = event->value;
    else if(event->code == ABS_MT_POSITION_X) touch->x = normalize(&touchpad->abs_x, event->value);
    else if(event->code == ABS_MT_POSITION_Y) touch->y = normalize(&touchpad->abs_y, event->value);
}

static void touchpad_destroy(struct touchpad* touchpad){
    wlr_log(WLR_INFO, "Gestures: Touchpad %s is gone", touchpad->name);
    end_gesture(touchpad);
    wl_list_remove(&touchpad->link);
    wl_event_source_remove(touchpad->source);
    close(touchpad->fd);
    free(touchpad);
}

static int handle_touchpad(int fd, uint32_t mask, void* data){
    struct touchpad* touchpad = data;
    struct input_event events[64];
    ssize_t n = read(fd, events, sizeof(events));
    if(n <= 0){
        if(n == 0 || (errno != EAGAIN && errno != EINTR)) touchpad_destroy(touchpad);
        return 0;
    }
    for(size_t i=0; i<n / sizeof(events[0]); i++) handle_event(touchpad, &events[i]);
    return 0;
}

#define HAS_BIT(bits, bit) ((bits)[(bit) / 8] >> ((bit) % 8) & 1)

static void try_open(struct newm_evdev* evdev, const char* name){
    if(strncmp(name, "event", 5)) return;
    struct touchpad* existing;
    wl_list_for_each(existing, &evdev->touchpads, link) if(!strcmp(existing->name, name)) return;

    char path[sizeof(INPUT_DIR) + NAME_MAX + 1];
    snprintf(path, sizeof(path), INPUT_DIR "/%s", name);
    int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if(fd < 0) return;

    unsigned char properties[INPUT_PROP_CNT / 8 + 1] = { 0 }, keys[KEY_CNT / 8 + 1] = { 0 };
    struct input_absinfo slots, x, y;
    if(ioctl(fd, EVIOCGPROP(sizeof(properties)), properties) < 0 || ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(keys)), keys) < 0 ||
            !HAS_BIT(properties, INPUT_PROP_POINTER) || !HAS_BIT(keys, BTN_TOOL_FINGER) || ioctl(fd, EVIOCGABS(ABS_MT_SLOT), &slots) < 0 ||
            ioctl(fd, EVIOCGABS(ABS_MT_POSITION_X), &x) < 0 || ioctl(fd, EVIOCGABS(ABS_MT_POSITION_Y), &y) < 0 ||
            x.maximum <= x.minimum || y.maximum <= y.minimum){
        close(fd);
        return;
    }

    struct touchpad* touchpad = calloc(1, sizeof(struct touchpad));
    if(!touchpad) abort();
    touchpad->evdev = evdev;
    touchpad->fd = fd;
    snprintf(touchpad->name, sizeof(touchpad->name), "%s", name);
    touchpad->abs_x = x;
    touchpad->abs_y = y;
    touchpad->slot = slots.value;
    touchpad->n_slots = slots.maximum + 1 < MAX_SLOTS ? slots.maximum + 1 : MAX_SLOTS;
    for(int i=0; i<MAX_SLOTS; i++) touchpad->slots[i].id = -1;
    touchpad->source = wl_event_loop_add_fd(evdev->layout->loop, fd, WL_EVENT_READABLE, handle_touchpad, touchpad);
    wl_list_insert(&evdev->touchpads, &touchpad->link);
    wlr_log(WLR_INFO, "Gestures: Using touchpad %s", name);
}

static int handle_inotify(int fd, uint32_t mask, void* data){
    struct newm_evdev* evdev = data;
    char buffer[4096] __attribute__((aligned(__alignof__(struct inotify_event))));
    ssize_t n = read(fd, buffer, sizeof(buffer));
    for(char* at = buffer; n > 0 && at < buffer + n; at += sizeof(struct inotify_event) + ((struct inotify_event*)at)->len){
        struct inotify_event* event = (struct inotify_event*)at;
        if(event->len) try_open(evdev, event->name);
    }
    return 0;
}

struct newm_evdev* newm_evdev_create(struct newm_layout* layout){
    struct newm_evdev* evdev = calloc(1, sizeof(struct newm_evdev));
    if(!evdev) abort();
    evdev->layout = layout;
    wl_list_init(&evdev->touchpads);

    /* Permissions are set after a device has been created */
    evdev->inotify_fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if(evdev->inotify_fd >= 0 && inotify_add_watch(evdev->inotify_fd, INPUT_DIR, IN_CREATE | IN_ATTRIB) >= 0){
        evdev->source = wl_event_loop_add_fd(layout->loop, evdev->inotify_fd, WL_EVENT_READABLE, handle_inotify, evdev);
    }

    DIR* dir = opendir(INPUT_DIR);
    for(struct dirent* entry; dir && (entry = readdir(dir));) try_open(evdev, entry->d_name);
    if(dir) closedir(dir);
    if(wl_list_empty(&evdev->touchpads)) wlr_log(WLR_ERROR, "Gestures: No touchpad accessible in " INPUT_DIR);
    return evdev;
}

void newm_evdev_destroy(struct newm_evdev* evdev){
    struct touchpad* touchpad, *tmp;
    wl_list_for_each_safe(touchpad, tmp, &evdev->touchpads, link) touchpad_destroy(touchpad);
    if(evdev->source) wl_event_source_remove(evdev->source);
    if(evdev->inotify_fd >= 0) close(evdev->inotify_fd);
    free(evdev);
}

bool newm_evdev_has_touchpads(const struct newm_evdev* evdev){
    return !wl_list_empty(&evdev->touchpads);
}

bool newm_evdev_is_captured(const struct newm_evdev* evdev){
    const struct touchpad* touchpad;
    wl_list_for_each(touchpad, &evdev->touchpads, link) if(touchpad->gesture.captured) return true;
    return false;
}

void newm_evdev_reset(struct newm_evdev* evdev){
    struct touchpad* touchpad;
    wl_list_for_each(touchpad, &evdev->touchpads, link) if(!touchpad->gesture.captured) begin_gesture(touchpad);
}
