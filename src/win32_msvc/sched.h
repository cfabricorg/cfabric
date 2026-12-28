#ifndef CF_WIN32_MSVC_SCHED_H
#define CF_WIN32_MSVC_SCHED_H

static inline int sched_yield(void) { return 0; }

#endif
