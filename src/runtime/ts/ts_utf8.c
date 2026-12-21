/* Shared conversions at the POSIX boundary. Pass a null length for paths,
 * which must not contain embedded zero bytes. */
static char *cf_ts_encode_utf8(const CfTsString *text, size_t *length) {
    size_t i, n = 0;
    char *bytes;
    if (text->length > (((size_t)-1) - 1) / 3) abort();
    bytes = malloc(3 * text->length + 1);
    if (!bytes) abort();
    for (i = 0; i < text->length; i++) {
        uint32_t c = text->text[i];
        if (!c && !length) {
            free(bytes);
            return 0;
        }
        if (c >= 0xd800 && c < 0xdc00 && i + 1 < text->length) {
            uint32_t low = text->text[i + 1];
            if (low >= 0xdc00 && low < 0xe000) {
                c = 0x10000 + ((c - 0xd800) << 10) + low - 0xdc00;
                i++;
            }
        }
        if (c >= 0xd800 && c < 0xe000) c = 0xfffd;
        n += cf_ts_core_utf8(bytes + n, c);
    }
    bytes[n] = 0;
    if (length) *length = n;
    return bytes;
}

/* Consume a maximal valid prefix of a malformed sequence per replacement
 * character. Enforce the scalar range in the first continuation byte. */
static CfTsString *cf_ts_decode_utf8(const unsigned char *bytes, size_t length) {
    size_t i = 0, n = 0;
    CfTsString *text;
    if (length > (((size_t)-1) - sizeof(CfTsString)) / 2) abort();
    text = cf_ts_new_string(length);
    while (i < length) {
        uint32_t c = bytes[i++];
        if (c >= 0x80) {
            if (c < 0xc2 || c > 0xf4) c = 0xfffd;
            else {
                int extra = c < 0xe0 ? 1 : (c < 0xf0 ? 2 : 3);
                uint32_t lo = c == 0xe0 ? 0xa0 : (c == 0xf0 ? 0x90 : 0x80);
                uint32_t hi = c == 0xed ? 0x9f : (c == 0xf4 ? 0x8f : 0xbf);
                c &= 63 >> extra;
                while (extra--) {
                    if (i == length || bytes[i] < lo || bytes[i] > hi) {
                        c = 0xfffd;
                        break;
                    }
                    c = (c << 6) | (bytes[i++] & 63);
                    lo = 0x80;
                    hi = 0xbf;
                }
            }
        }
        if (c >= 0x10000) {
            c -= 0x10000;
            text->text[n++] = 0xd800 + (c >> 10);
            c = 0xdc00 + (c & 1023);
        }
        text->text[n++] = c;
    }
    cf_ts_shrink_string(text, n);
    return text;
}

/* Public C boundary for TypeScript libraries and native modules. */
CfTsString *cf_ts_string_from_utf8(const char *bytes, size_t length) {
    return cf_ts_decode_utf8((const unsigned char *)bytes, length);
}

char *cf_ts_string_to_utf8(const CfTsString *text, size_t *length) {
    return cf_ts_encode_utf8(text, length);
}

CfTsString *cf_ts_string_retain(CfTsString *text) {
    return __cf_ts_string_retain(text);
}

void cf_ts_string_release(CfTsString *text) {
    __cf_ts_string_release(text);
}

static CfTsString *cf_ts_node_text(const char *s) {
    size_t n = 0;
    while (s[n]) n++;
    return cf_ts_decode_utf8((const unsigned char *)s, n);
}

CfTsString *__cf_ts_ascii_case(const CfTsString *s, bool upper) {
    CfTsString *text = cf_ts_new_string(s->length);
    for (size_t i = 0; i < s->length; i++) {
        uint16_t c = s->text[i];
        if (upper && c >= 'a' && c <= 'z') c -= 32;
        else if (!upper && c >= 'A' && c <= 'Z') c += 32;
        text->text[i] = c;
    }
    return text;
}
