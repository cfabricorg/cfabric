#ifndef CF_WIN32_MSVC_SYS_TIME_H
#define CF_WIN32_MSVC_SYS_TIME_H

#include <time.h>

#ifndef CLOCK_MONOTONIC
#define CLOCK_MONOTONIC 1
#endif
#ifndef CLOCK_REALTIME
#define CLOCK_REALTIME 0
#endif

int clock_gettime(int clk, struct timespec *ts);
int nanosleep(const struct timespec *req, struct timespec *rem);

#endif
