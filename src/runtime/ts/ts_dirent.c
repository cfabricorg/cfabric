/* Translate the host's mode bits to the type numbers used by fs.Dirent.
 * Only the object carries this discriminator, never its enumerable fields. */
static int cf_ts_file_type(unsigned int mode) {
    if (S_ISREG(mode)) return 1;
    if (S_ISDIR(mode)) return 2;
    if (S_ISLNK(mode)) return 3;
    if (S_ISFIFO(mode)) return 4;
    if (S_ISSOCK(mode)) return 5;
    if (S_ISCHR(mode)) return 6;
    if (S_ISBLK(mode)) return 7;
    return 0;
}

bool __cf_ts_file_type(const CfTsAny *entry, long long type) {
    cf_ts_core_expect_tag(entry, CF_TS_OBJECT, "Dirent or Stats");
    return ((const TsAggregate *)entry)->file_type == type;
}

void __cf_ts_dirent_init(CfTsAny *entry, CfTsAny *args) {
    cf_ts_node_field(entry, "name", __cf_ts_item(args, 0));
    cf_ts_node_field(entry, "parentPath", __cf_ts_item(args, 2));
    CfTsAny *type = __cf_ts_item(args, 1);
    if (type->tag == CF_TS_NUMBER && type->as.number >= 1 && type->as.number <= 7)
        ((TsAggregate *)entry)->file_type = type->as.number;
    __cf_ts_any_release(type);
}

static CfTsAny *cf_ts_dir_error(const CfTsString *name, const char *op, int err) {
    if (!cf_ts_guard_depth) {
        char *path = cf_ts_fs_path(name);
        cf_ts_fs_error(op, path);
    }
    CfTsAny *error = __cf_ts_any_object();
    cf_ts_node_field(error, "name", cf_ts_box_owned_string(cf_ts_node_text("Error")));
    cf_ts_node_field(error, "message", cf_ts_box_owned_string(cf_ts_node_text(strerror(err))));
    cf_ts_node_field(error, "path", cf_ts_box_owned_string(__cf_ts_string_retain((CfTsString *)name)));
    cf_ts_node_field(error, "syscall", cf_ts_box_owned_string(cf_ts_node_text(op)));
    cf_ts_node_field(error, "errno", __cf_ts_any_from_number(-err));
    const char *code = err == ENOENT ? "ENOENT" : err == ENOTDIR ? "ENOTDIR" :
                       err == EACCES ? "EACCES" : "UNKNOWN";
    cf_ts_node_field(error, "code", cf_ts_box_owned_string(cf_ts_node_text(code)));
    __cf_ts_raise(error, false);
    return 0;
}

CfTsAny *__cf_ts_stat(const CfTsString *name, CfTsAny *options, bool link) {
    struct stat status;
    char *path = cf_ts_fs_path(name);
    int rc = link ? lstat(path, &status) : stat(path, &status);
    int err = errno;
    free(path);
    if (rc) {
        CfTsAny *flag = options->tag == CF_TS_OBJECT ? cf_ts_node_get(options, "throwIfNoEntry") : 0;
        if ((err == ENOENT || err == ENOTDIR) && flag && flag->tag == CF_TS_BOOLEAN && !flag->as.boolean)
            return __cf_ts_any_empty(false);
        return cf_ts_dir_error(name, link ? "lstat" : "stat", err);
    }
    CfTsAny *out = __cf_ts_any_object();
    ((TsAggregate *)out)->file_type = cf_ts_file_type(status.st_mode);
    cf_ts_node_field(out, "mode", __cf_ts_any_from_number(status.st_mode));
    cf_ts_node_field(out, "size", __cf_ts_any_from_number(status.st_size));
    cf_ts_node_field(out, "uid", __cf_ts_any_from_number(status.st_uid));
    cf_ts_node_field(out, "gid", __cf_ts_any_from_number(status.st_gid));
    cf_ts_node_field(out, "ino", __cf_ts_any_from_number(status.st_ino));
    cf_ts_node_field(out, "dev", __cf_ts_any_from_number(status.st_dev));
    cf_ts_node_field(out, "nlink", __cf_ts_any_from_number(status.st_nlink));
    return out;
}

static int cf_ts_dir_compare(const void *a, const void *b) {
    const CfTsAny *x = ((const CfTsProperty *)a)->value;
    const CfTsAny *y = ((const CfTsProperty *)b)->value;
    if (x->tag == CF_TS_OBJECT) {
        x = cf_ts_node_get(x, "name");
        y = cf_ts_node_get(y, "name");
    }
    const CfTsString *l = x->as.string, *r = y->as.string;
    for (size_t i = 0; i < l->length && i < r->length; i++) {
        if (l->text[i] != r->text[i]) return (int)l->text[i] - (int)r->text[i];
    }
    return (l->length > r->length) - (l->length < r->length);
}

CfTsAny *__cf_ts_readdir(CfTsString *name, CfTsAny *options) {
    bool types = options->tag == CF_TS_OBJECT && cf_ts_option_flag(options, "withFileTypes");
    if (options->tag == CF_TS_OBJECT && cf_ts_option_flag(options, "recursive"))
        return cf_ts_type_error("recursive readdirSync is unsupported");
    CfTsAny *encoding = options->tag == CF_TS_OBJECT ? cf_ts_node_get(options, "encoding") : options;
    if (encoding && encoding->tag == CF_TS_STRING && !cf_ts_node_equal(encoding->as.string, "utf8") &&
        !cf_ts_node_equal(encoding->as.string, "utf-8")) return cf_ts_type_error("readdirSync requires utf8");
    char *path = cf_ts_fs_path(name);
    DIR *dir = opendir(path);
    int err = errno;
    if (!dir) {
        free(path);
        return cf_ts_dir_error(name, "scandir", err);
    }
    CfTsAny *out = __cf_ts_any_array();
    size_t base = 0;
    while (path[base]) base++;
    for (;;) {
        errno = 0;
        struct dirent *entry = readdir(dir);
        if (!entry) { err = errno; break; }
        const char *file = entry->d_name;
        if (file[0] == '.' && (!file[1] || (file[1] == '.' && !file[2]))) continue;
        CfTsAny *item;
        if (types) {
            size_t len = 0;
            while (file[len]) len++;
            char *full = malloc(base + 2 + len);
            if (!full) abort();
            memcpy(full, path, base);
            full[base] = '/';
            memcpy(full + base + 1, file, len+1);
            struct stat status;
            int rc = lstat(full, &status);
            err = errno;
            free(full);
            if (rc) break;
            item = __cf_ts_any_object();
            ((TsAggregate *)item)->file_type = cf_ts_file_type(status.st_mode);
            cf_ts_node_field(item, "name", cf_ts_box_owned_string(cf_ts_node_text(file)));
            cf_ts_node_field(item, "parentPath", __cf_ts_any_from_string(name));
        } else item = cf_ts_box_owned_string(cf_ts_node_text(file));
        __cf_ts_array_push(out, item);
        __cf_ts_any_release(item);
    }
    closedir(dir);
    free(path);
    if (err) {
        __cf_ts_any_release(out);
        return cf_ts_dir_error(name, "scandir", err);
    }
    CfTsCollection *items = out->as.collection;
    if (items->length > 1) qsort(items->entries, items->length, sizeof(CfTsProperty), cf_ts_dir_compare);
    return out;
}
