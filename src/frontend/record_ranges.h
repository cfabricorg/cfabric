#ifndef CF_RECORD_RANGES_H
#define CF_RECORD_RANGES_H

/* Read independent, LF-delimited ranges from a regular file. The caller
 * owns the descriptor and gives each worker a reusable buffer. No seek or
 * shared file position is needed, including on the serial fallback path. */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>

#ifndef CF_RECORD_INTERRUPTED
#define CF_RECORD_INTERRUPTED (errno == EINTR)
#endif

typedef struct {
    char *data;
    size_t capacity;
} CfRecordBuffer;

enum { CF_RECORD_BLOCK = 262144, CF_RECORD_PEEK = 4096 };

static inline int cf_read_at(int fd, char *dest, size_t n, int64_t pos) {
    while (n) {
        ssize_t got = pread(fd, dest, n, pos);
        if (got < 0 && CF_RECORD_INTERRUPTED) continue;
        if (got <= 0) return 0;
        dest += got;
        n -= got;
        pos += got;
    }
    return 1;
}

/* A boundary moves forward through the first LF at or after it, or
 * to EOF. Two boundaries in the same long record yield an empty range.
 * Only the worker owning that record extends its read beyond the peek. */
static inline int cf_record_range(CfRecordBuffer *buf, int fd, int64_t pos, int64_t size,
                                  const char **begin, const char **end) {
    size_t n = CF_RECORD_BLOCK + CF_RECORD_PEEK;
    uint64_t remaining = size - pos;
    if (remaining < n) n = (size_t)remaining;
    size_t used = 0, skip = 0;
    for (;;) {
        if (buf->capacity < n) {
            char *data = realloc(buf->data, n);
            if (!data) return 0;
            buf->data = data;
            buf->capacity = n;
        }
        char *p = buf->data;
        if (!cf_read_at(fd, p + used, n - used, pos + used)) return 0;
        if (!used && pos) {
            const char *lf = memchr(p, 10, n < CF_RECORD_BLOCK ? n : CF_RECORD_BLOCK);
            if (!lf) {
                *begin = *end = p;
                return 1;
            }
            skip = lf + 1 - p;
        }
        *begin = p + skip;
        size_t from = used ? used : CF_RECORD_BLOCK;
        if (from < n) {
            const char *lf = memchr(p + from, 10, n - from);
            if (lf) {
                *end = lf + 1;
                return 1;
            }
        }
        if (remaining == n) {
            *end = p + n;
            return 1;
        }
        if (n > (size_t)-1 / 2) return 0;
        used = n;
        n *= 2;
        if (remaining < n) n = (size_t)remaining;
    }
}
#endif
