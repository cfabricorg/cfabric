#ifndef CF_RE_DFA_PACK_H
#define CF_RE_DFA_PACK_H

#include "re_dfa.h"

/* Counted ASCII readers embed the width and initial state separately and
 * need only the low half of the byte map. */
static inline size_t cf_re_ascii_size(const CfReDfa *d) {
    return 128 + d->width * d->count;
}

static inline void cf_re_pack_ascii(uint8_t *map, const CfReDfa *d) {
    memcpy(map, d->classes, 128);
    memcpy(map + 128, d->next, d->width * d->count);
}

/* Byte representation for the CORE cfrt_re_test entry point. The initial
 * state, end flag, width minus one and optional unanchored start bytes
 * precede the alphabet and compact rows. */
static inline size_t cf_re_packed_size(const CfReDfa *d) {
    return 5 + sizeof(d->classes) + d->width * d->count;
}

static inline void cf_re_pack(uint8_t *table, const CfReDfa *d) {
    table[0] = d->initial;
    table[1] = d->end;
    table[2] = d->width - 1;
    table[3] = d->anchored ? 0 : d->first_byte;
    table[4] = 0;
    if (table[3]) {
        const uint8_t *start = d->next + d->initial * d->width;
        unsigned s = start[d->classes[table[3]]];
        if (s && s < 128) {
            /* Skip the first byte if consuming the second would give the
             * same state as restarting there. Record a unique exception. */
            const uint8_t *row = d->next + s * d->width;
            for (unsigned c = 1; c < 256; c++) {
                unsigned k = d->classes[c];
                if (row[k] == start[k]) continue;
                if (table[4]) { table[4] = 0; break; }
                table[4] = c;
            }
        }
    }
    memcpy(table + 5, d->classes, sizeof(d->classes));
    memcpy(table + 5 + sizeof(d->classes), d->next, d->width * d->count);
}

#endif
