/* Shared CFabric compact regex matcher core.
 *
 * Language-agnostic zero-dependency matcher supporting:
 *   .   any single byte
 *   ^   start anchor
 *   $   end anchor
 *   *   0 or more of preceding atom
 *   +   1 or more of preceding atom
 *   ?   0 or 1 of preceding atom
 *   \d  digit [0-9]
 *   \w  word [A-Za-z0-9_]
 *   \s  whitespace
 *   \x  escaped literal x
 *   [..] character class (supports ranges a-z and negation [^...])
 *
 * Entry points:
 *   cfrt_re_match(pattern, text)  -> 1 if matched at start, else 0
 *   cfrt_re_search(pattern, text) -> start index of first match, or -1 */

static int cf_re_is_digit(unsigned char c) { return c >= '0' && c <= '9'; }
static int cf_re_is_word(unsigned char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') || c == '_';
}
static int cf_re_is_space(unsigned char c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\v' || c == '\f';
}

/* Match one atom at p against byte c; returns pointer past atom or NULL. */
static const char *cf_re_atom_match(const char *p, unsigned char c, int *matched) {
    *matched = 0;
    if (*p == '.') { *matched = (c != '\0' && c != '\n'); return p + 1; }
    if (*p == '\\' && p[1]) {
        char e = p[1];
        if (e == 'd') *matched = cf_re_is_digit(c);
        else if (e == 'w') *matched = cf_re_is_word(c);
        else if (e == 's') *matched = cf_re_is_space(c);
        else *matched = (c == (unsigned char)e);
        return p + 2;
    }
    if (*p == '[') {
        p++;
        int neg = 0;
        if (*p == '^') { neg = 1; p++; }
        int hit = 0;
        while (*p && *p != ']') {
            if (p[1] == '-' && p[2] && p[2] != ']') {
                if (c >= (unsigned char)p[0] && c <= (unsigned char)p[2]) hit = 1;
                p += 3;
            } else {
                if (c == (unsigned char)*p) hit = 1;
                p++;
            }
        }
        if (*p == ']') p++;
        *matched = neg ? !hit : hit;
        return p;
    }
    *matched = (c == (unsigned char)*p);
    return p + 1;
}

static const char *cf_re_atom_skip(const char *p) {
    if (*p == '\\' && p[1]) return p + 2;
    if (*p == '[') {
        p++;
        while (*p && *p != ']') p++;
        if (*p == ']') p++;
        return p;
    }
    return p + 1;
}

static int cf_re_here(const char *p, const char *s);

/* Match a branch [p, pend) followed by continuation `rest` starting at `s`. */
static int cf_re_seq(const char *p, const char *pend, const char *rest, const char *s) {
    if (p >= pend) return (*rest == '\0') ? 1 : cf_re_here(rest, s);
    if (*p == '$' && p + 1 == pend) return (*s == '\0') && cf_re_here(rest, s);

    if (*p == '(') {
        int depth = 1;
        const char *q = p + 1;
        while (q < pend && depth > 0) {
            if (*q == '\\' && q + 1 < pend) { q += 2; continue; }
            if (*q == '[') {
                q++;
                while (q < pend && *q != ']') q++;
                if (q < pend) q++;
                continue;
            }
            if (*q == '(') depth++;
            else if (*q == ')') depth--;
            if (depth > 0) q++;
        }
        const char *grp_end = q;
        const char *after = (grp_end < pend && *grp_end == ')') ? grp_end + 1 : grp_end;
        const char *alt = p + 1;
        while (alt <= grp_end) {
            int d = 0;
            const char *ae = alt;
            while (ae < grp_end) {
                if (*ae == '\\' && ae + 1 < grp_end) { ae += 2; continue; }
                if (*ae == '[') {
                    ae++;
                    while (ae < grp_end && *ae != ']') ae++;
                    if (ae < grp_end) ae++;
                    continue;
                }
                if (*ae == '(') d++;
                else if (*ae == ')') d--;
                else if (*ae == '|' && d == 0) break;
                ae++;
            }
            char tmp[256];
            size_t rlen = (size_t)(pend - after);
            size_t extra = 0;
            while (rest[extra]) extra++;
            if (rlen + extra < sizeof(tmp) - 1) {
                for (size_t k = 0; k < rlen; k++) tmp[k] = after[k];
                for (size_t k = 0; k < extra; k++) tmp[rlen + k] = rest[k];
                tmp[rlen + extra] = '\0';
                if (cf_re_seq(alt, ae, tmp, s)) return 1;
            }
            if (ae >= grp_end) break;
            alt = ae + 1;
        }
        return 0;
    }

    const char *next = cf_re_atom_skip(p);
    if (next < pend && *next == '{') {
        const char *q = next + 1;
        int min_r = 0, max_r = 0;
        while (q < pend && cf_re_is_digit((unsigned char)*q)) { min_r = min_r * 10 + (*q - '0'); q++; }
        if (q < pend && *q == ',') {
            q++;
            if (q < pend && *q == '}') max_r = 1000000;
            else while (q < pend && cf_re_is_digit((unsigned char)*q)) { max_r = max_r * 10 + (*q - '0'); q++; }
        } else {
            max_r = min_r;
        }
        if (q < pend && *q == '}') {
            const char *after = q + 1;
            int cnt = 0;
            const char *t = s;
            while (cnt < max_r && *t) {
                int m = 0;
                (void)cf_re_atom_match(p, (unsigned char)*t, &m);
                if (!m) break;
                t++;
                cnt++;
            }
            while (cnt >= min_r) {
                if (cf_re_seq(after, pend, rest, s + cnt)) return 1;
                cnt--;
            }
            return 0;
        }
    }
    if (next < pend && (*next == '*' || *next == '+' || *next == '?')) {
        char q = *next;
        const char *after = next + 1;
        if (q == '?') {
            int m = 0;
            if (*s) {
                (void)cf_re_atom_match(p, (unsigned char)*s, &m);
                if (m && cf_re_seq(after, pend, rest, s + 1)) return 1;
            }
            return cf_re_seq(after, pend, rest, s);
        }
        if (q == '*') {
            const char *t = s;
            while (*t) {
                int m = 0;
                (void)cf_re_atom_match(p, (unsigned char)*t, &m);
                if (!m) break;
                t++;
            }
            while (t >= s) {
                if (cf_re_seq(after, pend, rest, t)) return 1;
                t--;
            }
            return 0;
        }
        const char *t = s;
        while (*t) {
            int m = 0;
            (void)cf_re_atom_match(p, (unsigned char)*t, &m);
            if (!m) break;
            t++;
        }
        while (t > s) {
            if (cf_re_seq(after, pend, rest, t)) return 1;
            t--;
        }
        return 0;
    }

    if (*s == '\0') return 0;
    int m = 0;
    const char *after = cf_re_atom_match(p, (unsigned char)*s, &m);
    if (m) return cf_re_seq(after, pend, rest, s + 1);
    return 0;
}

static int cf_re_here(const char *p, const char *s) {
    const char *pend = p;
    while (*pend) pend++;
    return cf_re_seq(p, pend, "", s);
}

uint64_t cfrt_re_match(const char *pattern, const char *text) {
    if (!pattern || !text) return 0u;
    if (*pattern == '^') pattern++;
    return cf_re_here(pattern, text) ? 1u : 0u;
}

long long cfrt_re_search(const char *pattern, const char *text) {
    if (!pattern || !text) return -1;
    if (*pattern == '^') return cf_re_here(pattern + 1, text) ? 0 : -1;
    /* Decode the required literal run once. Leave quantified atoms to
     * the matcher, since their length can vary or they may be absent. */
    const char *end = pattern;
    while (*end) end++;
    const char *tail = pattern;
    while (tail < end) {
        char c = *tail;
        if (c == '.' || c == '[' || c == '(' || c == '\\' || c == '$') break;
        char q = tail[1];
        if (q == '*' || q == '+' || q == '?' || q == '{') break;
        tail++;
    }
    if (tail != pattern) {
        for (const char *s = text; *s; s++) {
            if (*s != *pattern) continue;
            const char *p = pattern + 1, *t = s + 1;
            while (p < tail && *p == *t) { p++; t++; }
            if (p == tail && (tail == end || cf_re_seq(tail, end, "", t))) return s - text;
        }
        return -1;
    }
    for (long long i = 0; ; i++) {
        if (cf_re_seq(pattern, end, "", text + i)) return i;
        if (text[i] == '\0') break;
    }
    return -1;
}

/* The Python frontend emits an initial state, strict-end flag, width
 * minus one, optional start bytes, class map and compact transition matrix.
 * A loop or branch may have rebound the candidate compiled pattern. */
uint64_t cfrt_re_test(const unsigned char *table, const unsigned char *text,
                      const char *expected, const char *pattern) {
    if (pattern != expected) return cfrt_re_search(pattern, (const char *)text) >= 0;
    if (!text) return 0;
    unsigned s = table[0], width = table[2] + 1;
    /* A zero start byte disables seeking for nullable patterns, anchors
     * and multiple possible starts. CORE has no libc dependency. */
    unsigned first = table[3], second = table[4];
    if (first) {
        while (*text && (*text != first || (second && text[1] != second))) text++;
        if (!*text) return 0;
    }
    const unsigned char *map = table + 5;
    const unsigned char *step = map + 256;
    if (!table[1]) {
        while (s && s < 128 && *text) s = step[s * width + map[*text++]];
    } else {
        while (s && *text) s = step[(s & 127) * width + map[*text++]];
    }
    return s >= 128;
}
