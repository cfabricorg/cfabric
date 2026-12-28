/* ============================================================================
 * CFabric — Win32 / MSVC compatibility layer for native CLI & JIT builds
 *
 * Force-included ahead of CLI/JIT translation units when compiling with MSVC
 * (meson.build). Reuses src/embed/msvc_compat.h for GCC builtins/attributes
 * and adds the small set of POSIX type/macro shims used by the CLI/runtime.
 * ============================================================================ */
#ifndef CF_WIN32_COMPAT_H
#define CF_WIN32_COMPAT_H

#ifdef _MSC_VER
#include "embed/msvc_compat.h"

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <io.h>
#include <process.h>
#include <sys/stat.h>

#ifndef __builtin_bswap16
#define __builtin_bswap16(x) _byteswap_ushort((unsigned short)(x))
#endif
#ifndef __builtin_bswap32
#define __builtin_bswap32(x) _byteswap_ulong((unsigned long)(x))
#endif
#ifndef __builtin_bswap64
#define __builtin_bswap64(x) _byteswap_uint64((unsigned long long)(x))
#endif

#ifndef __ATOMIC_RELAXED
#define __ATOMIC_RELAXED 0
#define __ATOMIC_ACQUIRE 2
#define __ATOMIC_RELEASE 3
#define __ATOMIC_SEQ_CST 5
#endif

static __forceinline uint32_t cf_msvc_atomic_load_u32(volatile uint32_t *p) {
    uint32_t v = *p;
    _ReadWriteBarrier();
    return v;
}
static __forceinline void cf_msvc_atomic_store_u32(volatile uint32_t *p, uint32_t v) {
    _ReadWriteBarrier();
    *p = v;
    _ReadWriteBarrier();
}
#define __atomic_load_n(ptr, memorder) cf_msvc_atomic_load_u32((volatile uint32_t *)(ptr))
#define __atomic_store_n(ptr, val, memorder) cf_msvc_atomic_store_u32((volatile uint32_t *)(ptr), (uint32_t)(val))
#define __atomic_fetch_add(ptr, val, memorder) ((int)_InterlockedExchangeAdd((volatile long *)(ptr), (long)(val)))

#ifndef SIGKILL
#define SIGKILL 9
#endif

struct timespec;
int clock_gettime(int clk, struct timespec *ts);
int nanosleep(const struct timespec *req, struct timespec *rem);

#ifndef _Thread_local
#define _Thread_local __declspec(thread)
#endif

typedef ptrdiff_t ssize_t;

#ifndef PATH_MAX
#define PATH_MAX 4096
#endif

#ifndef STDIN_FILENO
#define STDIN_FILENO  0
#define STDOUT_FILENO 1
#define STDERR_FILENO 2
#endif

#ifndef CLOCK_MONOTONIC
#define CLOCK_MONOTONIC 1
#endif
#ifndef CLOCK_REALTIME
#define CLOCK_REALTIME 0
#endif
#ifndef O_DIRECTORY
#define O_DIRECTORY 0
#endif
#ifndef O_CLOEXEC
#define O_CLOEXEC 0
#endif
#ifndef O_NOFOLLOW
#define O_NOFOLLOW 0
#endif
#ifndef S_ISFIFO
#define S_ISFIFO(m) 0
#endif
#ifndef _CRT_NONSTDC_NO_DEPRECATE
#define _CRT_NONSTDC_NO_DEPRECATE 1
#endif

#ifndef F_OK
#define F_OK 0
#define W_OK 2
#define R_OK 4
#define X_OK 0
#endif

#ifndef S_ISREG
#define S_ISREG(m) (((m) & _S_IFMT) == _S_IFREG)
#endif
#ifndef S_ISDIR
#define S_ISDIR(m) (((m) & _S_IFMT) == _S_IFDIR)
#endif

#ifndef strdup
#define strdup _strdup
#endif
#ifndef strcasecmp
#define strcasecmp _stricmp
#endif
#ifndef strncasecmp
#define strncasecmp _strnicmp
#endif
#ifndef chmod
#define chmod _chmod
#endif

#endif /* _MSC_VER */
#endif /* CF_WIN32_COMPAT_H */
