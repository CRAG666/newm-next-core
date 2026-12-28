#ifndef WM_MEMORY_H
#define WM_MEMORY_H

/* Give back what is not in use: Free memory of the heap, and code which can be read again from its file. Does not need any swap */
void wm_memory_trim();

#endif
