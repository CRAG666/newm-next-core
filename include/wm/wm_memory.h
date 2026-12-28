#ifndef WM_MEMORY_H
#define WM_MEMORY_H

void wm_memory_init();

/* Give back free memory of the heap */
void wm_memory_trim();

#endif
