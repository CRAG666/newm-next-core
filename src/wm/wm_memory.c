#include <malloc.h>
#include "wm/wm_memory.h"

#define LARGE (128 * 1024)

/* By default the first large buffer to be freed moves all of the following ones to the heap, which keeps them */
void wm_memory_init(){
    mallopt(M_MMAP_THRESHOLD, LARGE);
    mallopt(M_TRIM_THRESHOLD, LARGE);
}

void wm_memory_trim(){
    malloc_trim(0);
}
