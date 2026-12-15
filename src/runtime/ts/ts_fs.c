/* Synchronous node:fs subset. Included after the TS CORE prelude.
 * Buffer bytes follow the reference-counted box, so release needs no special
 * case. Paths and text cross the libc boundary as UTF-8. */
int access(const char *path, int mode);
int unlink(const char *path);
int rename(const char *from, const char *to);
void *fopen(const char *path, const char *mode);
size_t fread(void *data, size_t size, size_t count, void *stream);
size_t fwrite(const void *data, size_t size, size_t count, void *stream);
int ferror(void *stream);
int fclose(void *stream);

static void cf_ts_fs_error(const char *operation, const char *path) {
    fprintf(stderr, "cfabric: TypeScript: node:fs %s failed: %s\n", operation, path);
    exit(1);
}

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

static char *cf_ts_fs_path(const CfTsString *name) {
    char *path = cf_ts_encode_utf8(name, 0);
    if (!path) cf_ts_core_error("node:fs path contains a null byte");
    return path;
}

bool __cf_ts_fs_exists(const CfTsString *name) {
    char *path = cf_ts_encode_utf8(name, 0);
    bool exists;
    if (!path) return false;
    exists = access(path, 0) == 0;
    free(path);
    return exists;
}

void __cf_ts_fs_unlink(const CfTsString *name) {
    char *path = cf_ts_fs_path(name);
    if (unlink(path)) cf_ts_fs_error("unlinkSync", path);
    free(path);
}

void __cf_ts_fs_rename(const CfTsString *from, const CfTsString *to) {
    char *old_path = cf_ts_fs_path(from);
    char *new_path = cf_ts_fs_path(to);
    if (rename(old_path, new_path)) cf_ts_fs_error("renameSync", old_path);
    free(new_path);
    free(old_path);
}

CfTsAny *__cf_ts_fs_read(const CfTsString *name) {
    char *path = cf_ts_fs_path(name);
    void *file = fopen(path, "rb");
    size_t length = 0, capacity = 8192;
    CfTsAny *data;
    if (!file) cf_ts_fs_error("readFileSync", path);
    data = malloc(sizeof(CfTsAny) + capacity);
    if (!data) abort();
    for (;;) {
        size_t used = fread((unsigned char *)(data + 1) + length, 1, capacity - length, file);
        length += used;
        if (!used) break;
        if (length == capacity) {
            if (capacity > (((size_t)-1) - sizeof(CfTsAny)) / 2) abort();
            capacity *= 2;
            data = realloc(data, sizeof(CfTsAny) + capacity);
            if (!data) abort();
        }
    }
    if (ferror(file) || fclose(file)) cf_ts_fs_error("readFileSync", path);
    free(path);
    data->lifetime.refs = 1;
    data->tag = CF_TS_BUFFER;
    data->as.byte_length = length;
    return data;
}

/* Consume a maximal valid prefix of a malformed sequence per replacement
 * character. Enforce the scalar range in the first continuation byte. */
CfTsString *__cf_ts_buffer_text(const CfTsAny *data) {
    const unsigned char *bytes = (const unsigned char *)(data + 1);
    size_t i = 0, n = 0, length;
    CfTsString *text;
    if (data->tag == CF_TS_STRING) return __cf_ts_string_retain(data->as.string);
    cf_ts_core_expect_tag(data, CF_TS_BUFFER, "Buffer");
    length = data->as.byte_length;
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
    text->length = n;
    return text;
}

void __cf_ts_fs_write(const CfTsString *name, const CfTsAny *data) {
    char *path = cf_ts_fs_path(name);
    void *file;
    char *bytes;
    size_t length;
    if (data->tag == CF_TS_BUFFER) {
        bytes = (char *)(data + 1);
        length = data->as.byte_length;
    } else {
        cf_ts_core_expect_tag(data, CF_TS_STRING, "string or Buffer");
        bytes = cf_ts_encode_utf8(data->as.string, &length);
    }
    file = fopen(path, "wb");
    if (!file || fwrite(bytes, 1, length, file) != length || fclose(file))
        cf_ts_fs_error("writeFileSync", path);
    if (data->tag == CF_TS_STRING) free(bytes);
    free(path);
}
