#ifndef WM_ICC_H
#define WM_ICC_H

#include <stdint.h>

/* Edge of the lookup table */
#define WM_ICC_SIZE 33

/*
 * What to send to a display with this profile for colors in sRGB: WM_ICC_SIZE^3 of them, red first, each with 10 bits per
 * channel starting with red in the lowest ones. To be freed, NULL if there is no usable profile at path
 */
uint32_t* wm_icc_load(const char* path);

#endif
