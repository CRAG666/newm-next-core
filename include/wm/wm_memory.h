#ifndef WM_MEMORY_H
#define WM_MEMORY_H

#include <stdbool.h>

void wm_memory_init();

/*
 * newm goes without huge pages. A program it starts would inherit that: fork is taken care of, whereas posix_spawn and popen have to
 * be called in between true and false
 */
void wm_memory_allow_huge_pages(bool allowed);

/* Give back free memory of the heap */
void wm_memory_trim();

#endif
