#ifndef CF_DEPENDENCE_H
#define CF_DEPENDENCE_H
#include "affine.h"

/* All accesses to one base must fit a single iteration's byte interval.
 * Include reads in the envelope to reject recurrences such as a[i-1]. */
typedef struct {
    CfAffine bytes;
    bool seen, written;
} CfAccessWindow;

static inline bool cf_access_window_add(CfAccessWindow *win, CfAffine a, bool write) {
    if (!win->seen) {
        win->bytes = a;
        win->seen = true;
    } else {
        if (win->bytes.stride != a.stride) return false;
        if (a.lo < win->bytes.lo) win->bytes.lo = a.lo;
        if (a.hi > win->bytes.hi) win->bytes.hi = a.hi;
    }
    win->written |= write;
    return true;
}

static inline bool cf_access_window_disjoint(const CfAccessWindow *win, int64_t step) {
    if (!win->written) return true;
    if (!step || step < -INT32_MAX || step > INT32_MAX) return false;
    int64_t delta = step * win->bytes.stride;
    return (delta < 0 ? -delta : delta) > (int64_t)win->bytes.hi - win->bytes.lo;
}
#endif
