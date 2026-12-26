#ifndef CF_RE_DFA_PACK_H
#define CF_RE_DFA_PACK_H

#include "re_dfa.h"

/* Byte representation for the CORE cfrt_re_test entry point. The initial
 * state, end flag and width minus one precede the alphabet and compact rows. */
static inline size_t cf_re_packed_size(const CfReDfa *d) {
    return 3 + sizeof(d->classes) + d->width * d->count;
}

static inline void cf_re_pack(uint8_t *table, const CfReDfa *d) {
    table[0] = d->initial;
    table[1] = d->end;
    table[2] = d->width - 1;
    memcpy(table + 3, d->classes, sizeof(d->classes));
    memcpy(table + 3 + sizeof(d->classes), d->next, d->width * d->count);
}

#endif
