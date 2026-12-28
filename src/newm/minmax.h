#ifndef NEWM_MINMAX_H
#define NEWM_MINMAX_H

/* fmin and fmax are function calls because of NaN, and turn integers into doubles */
#define NEWM_ORDERED(X) X(int, int) X(uint, unsigned) X(long, long) X(ulong, unsigned long) X(float, float) X(double, double)

#define NEWM_DEFINE(name, type) \
    static inline type newm_min_##name(type a, type b){ return a < b ? a : b; } \
    static inline type newm_max_##name(type a, type b){ return a > b ? a : b; }
NEWM_ORDERED(NEWM_DEFINE)
#undef NEWM_DEFINE

#define NEWM_MIN_CASE(name, type) , type: newm_min_##name
#define NEWM_MAX_CASE(name, type) , type: newm_max_##name
#define min(a, b) _Generic((a) + (b) NEWM_ORDERED(NEWM_MIN_CASE))(a, b)
#define max(a, b) _Generic((a) + (b) NEWM_ORDERED(NEWM_MAX_CASE))(a, b)

#endif
