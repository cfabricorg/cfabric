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

static CfTsAny *cf_ts_read_stream(void *file, const char *path) {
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
    data->lifetime.refs = 1;
    data->tag = CF_TS_BUFFER;
    data->as.byte_length = length;
    return data;
}

CfTsAny *__cf_ts_fs_read(const CfTsString *name) {
    char *path = cf_ts_fs_path(name);
    CfTsAny *data = cf_ts_read_stream(fopen(path, "rb"), path);
    free(path);
    return data;
}

CfTsString *__cf_ts_buffer_text(const CfTsAny *data) {
    if (data->tag == CF_TS_STRING) return __cf_ts_string_retain(data->as.string);
    cf_ts_core_expect_tag(data, CF_TS_BUFFER, "Buffer");
    return cf_ts_decode_utf8((const unsigned char *)(data + 1), data->as.byte_length);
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
