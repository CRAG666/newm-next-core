#include <math.h>

#include "wm/wm_late.h"

#define MIN_MARGIN 1.5
#define MARGIN_DECAY .999
#define DURATION_DECAY .98
#define MAX_AGE 1000. // The refresh rate is not that precise

void wm_late_presented(struct wm_late* late, double at, double refresh, double duration){
    late->presented = at;
    late->refresh = refresh;
    if(late->target > 0.){
        bool missed = at > late->target + refresh / 2.;
        late->margin = missed ? fmin(refresh, 2. * late->margin) : late->margin * MARGIN_DECAY;
    }
    late->margin = fmax(MIN_MARGIN, late->margin);
    late->target = 0.;
    if(duration > 0.) late->duration = fmax(duration, DURATION_DECAY * late->duration);
}

double wm_late_delay(struct wm_late* late, double now){
    double age = now - late->presented;
    late->target = 0.;
    if(late->refresh <= 0. || late->duration <= 0. || age < 0. || age > MAX_AGE) return 0.;
    double next = late->presented + ceil(age / late->refresh) * late->refresh;
    double delay = next - now - late->duration - late->margin;
    if(delay <= 0.) return 0.;
    late->target = next;
    return delay;
}
