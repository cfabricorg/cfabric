#define _POSIX_C_SOURCE 200809L

#include "util.h"

#include <dirent.h>
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

static void set_error(char *error, size_t error_size, const char *fmt, ...) {
    if (!error || !error_size) return;
    va_list args;
    va_start(args, fmt);
    vsnprintf(error, error_size, fmt, args);
    va_end(args);
}

static char *dup_string(const char *text) {
    size_t length = strlen(text);
    char *copy = (char *)malloc(length + 1);
    if (!copy) return NULL;
    memcpy(copy, text, length + 1);
    return copy;
}

int cfpkg_read_file(const char *path, char **data, size_t *length,
                    char *error, size_t error_size) {
    FILE *file = fopen(path, "rb");
    if (!file) {
        set_error(error, error_size, "cannot open '%s': %s", path,
                  strerror(errno));
        return -1;
    }
    if (fseek(file, 0, SEEK_END) != 0) {
        set_error(error, error_size, "cannot seek '%s': %s", path,
                  strerror(errno));
        fclose(file);
        return -1;
    }
    long size = ftell(file);
    if (size < 0 || fseek(file, 0, SEEK_SET) != 0) {
        set_error(error, error_size, "cannot read '%s': %s", path,
                  strerror(errno));
        fclose(file);
        return -1;
    }
    char *buffer = (char *)malloc((size_t)size + 1);
    if (!buffer) {
        set_error(error, error_size, "out of memory reading '%s'", path);
        fclose(file);
        return -1;
    }
    size_t got = fread(buffer, 1, (size_t)size, file);
    if (got != (size_t)size || ferror(file)) {
        set_error(error, error_size, "cannot read '%s': %s", path,
                  strerror(errno));
        free(buffer);
        fclose(file);
        return -1;
    }
    fclose(file);
    buffer[got] = '\0';
    *data = buffer;
    if (length) *length = got;
    return 0;
}

int cfpkg_write_file_atomic(const char *path, const char *data, size_t length,
                            char *error, size_t error_size) {
    size_t plen = strlen(path);
    char *tmp = (char *)malloc(plen + 64);
    if (!tmp) {
        set_error(error, error_size, "out of memory");
        return -1;
    }
    snprintf(tmp, plen + 64, "%s.tmp.%ld", path, (long)getpid());
    FILE *file = fopen(tmp, "wb");
    if (!file) {
        set_error(error, error_size, "cannot create '%s': %s", tmp,
                  strerror(errno));
        free(tmp);
        return -1;
    }
    int ok = 1;
    if (length && fwrite(data, 1, length, file) != length) ok = 0;
    if (fclose(file) != 0) ok = 0;
    if (!ok) {
        set_error(error, error_size, "cannot write '%s': %s", tmp,
                  strerror(errno));
        remove(tmp);
        free(tmp);
        return -1;
    }
    if (rename(tmp, path) != 0) {
        set_error(error, error_size, "cannot replace '%s': %s", path,
                  strerror(errno));
        remove(tmp);
        free(tmp);
        return -1;
    }
    free(tmp);
    return 0;
}

int cfpkg_write_file(const char *path, const char *data, size_t length,
                     char *error, size_t error_size) {
    FILE *file = fopen(path, "wb");
    if (!file) {
        set_error(error, error_size, "cannot create '%s': %s", path,
                  strerror(errno));
        return -1;
    }
    if (length && fwrite(data, 1, length, file) != length) {
        set_error(error, error_size, "cannot write '%s': %s", path,
                  strerror(errno));
        fclose(file);
        return -1;
    }
    if (fclose(file) != 0) {
        set_error(error, error_size, "cannot close '%s': %s", path,
                  strerror(errno));
        return -1;
    }
    return 0;
}

int cfpkg_mkdir_p(const char *path, char *error, size_t error_size) {
    if (!path || !path[0]) {
        set_error(error, error_size, "empty directory path");
        return -1;
    }
    size_t length = strlen(path);
    char *copy = (char *)malloc(length + 1);
    if (!copy) {
        set_error(error, error_size, "out of memory");
        return -1;
    }
    memcpy(copy, path, length + 1);
    while (length > 1 && copy[length - 1] == '/') copy[--length] = '\0';
    for (char *cursor = copy + 1; *cursor; cursor++) {
        if (*cursor != '/') continue;
        *cursor = '\0';
        if (mkdir(copy, 0777) != 0 && errno != EEXIST) {
            set_error(error, error_size, "cannot create directory '%s': %s",
                      copy, strerror(errno));
            free(copy);
            return -1;
        }
        *cursor = '/';
    }
    if (mkdir(copy, 0777) != 0 && errno != EEXIST) {
        set_error(error, error_size, "cannot create directory '%s': %s", copy,
                  strerror(errno));
        free(copy);
        return -1;
    }
    struct stat st;
    if (stat(copy, &st) != 0 || !S_ISDIR(st.st_mode)) {
        set_error(error, error_size, "'%s' is not a directory", path);
        free(copy);
        return -1;
    }
    free(copy);
    return 0;
}

static int remove_tree(const char *path, char *error, size_t error_size) {
    struct stat st;
    if (lstat(path, &st) != 0) {
        if (errno == ENOENT) return 0;
        set_error(error, error_size, "cannot access '%s': %s", path,
                  strerror(errno));
        return -1;
    }
    if (!S_ISDIR(st.st_mode)) {
        if (unlink(path) != 0) {
            set_error(error, error_size, "cannot remove '%s': %s", path,
                      strerror(errno));
            return -1;
        }
        return 0;
    }
    DIR *dir = opendir(path);
    if (!dir) {
        set_error(error, error_size, "cannot open directory '%s': %s", path,
                  strerror(errno));
        return -1;
    }
    int result = 0;
    struct dirent *entry;
    while ((entry = readdir(dir)) != NULL) {
        if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, ".."))
            continue;
        size_t length = strlen(path) + 1 + strlen(entry->d_name) + 1;
        char *child = (char *)malloc(length);
        if (!child) {
            set_error(error, error_size, "out of memory");
            result = -1;
            break;
        }
        snprintf(child, length, "%s/%s", path, entry->d_name);
        if (remove_tree(child, error, error_size) != 0) result = -1;
        free(child);
        if (result != 0) break;
    }
    closedir(dir);
    if (result != 0) return -1;
    if (rmdir(path) != 0) {
        set_error(error, error_size, "cannot remove directory '%s': %s", path,
                  strerror(errno));
        return -1;
    }
    return 0;
}

int cfpkg_remove_tree(const char *path, char *error, size_t error_size) {
    return remove_tree(path, error, error_size);
}

int cfpkg_path_exists(const char *path) {
    struct stat st;
    return lstat(path, &st) == 0;
}

int cfpkg_is_regular_file(const char *path) {
    struct stat st;
    return stat(path, &st) == 0 && S_ISREG(st.st_mode);
}

int cfpkg_is_directory(const char *path) {
    struct stat st;
    return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

char *cfpkg_find_package_root(char *error, size_t error_size) {
    char cwd[4096];
    if (!getcwd(cwd, sizeof(cwd))) {
        set_error(error, error_size, "cannot determine current directory: %s",
                  strerror(errno));
        return NULL;
    }
    char *dir = dup_string(cwd);
    if (!dir) {
        set_error(error, error_size, "out of memory");
        return NULL;
    }
    for (;;) {
        size_t length = strlen(dir) + sizeof("/cfabric.toml");
        char *manifest = (char *)malloc(length);
        if (!manifest) {
            set_error(error, error_size, "out of memory");
            free(dir);
            return NULL;
        }
        snprintf(manifest, length, "%s/cfabric.toml", dir);
        int found = cfpkg_is_regular_file(manifest);
        free(manifest);
        if (found) return dir;
        size_t dir_len = strlen(dir);
        if (dir_len == 1 && dir[0] == '/') break;
        char *slash = strrchr(dir, '/');
        if (!slash) break;
        if (slash == dir) {
            dir[1] = '\0';
        } else {
            *slash = '\0';
        }
    }
    free(dir);
    set_error(error, error_size,
              "could not find cfabric.toml in current directory or any parent");
    return NULL;
}

static int executable_file(const char *path) {
    struct stat st;
    return path && path[0] && stat(path, &st) == 0 && S_ISREG(st.st_mode) &&
           access(path, X_OK) == 0;
}

static char *path_join(const char *dir, const char *name) {
    size_t dir_len = strlen(dir);
    size_t name_len = strlen(name);
    int slash = dir_len > 0 && dir[dir_len - 1] != '/';
    char *joined = (char *)malloc(dir_len + (size_t)slash + name_len + 1);
    if (!joined) return NULL;
    memcpy(joined, dir, dir_len);
    size_t offset = dir_len;
    if (slash) joined[offset++] = '/';
    memcpy(joined + offset, name, name_len + 1);
    return joined;
}

static char *search_path(const char *name) {
    const char *path = getenv("PATH");
    if (!path) return NULL;
    const char *start = path;
    for (;;) {
        const char *end = strchr(start, ':');
        size_t length = end ? (size_t)(end - start) : strlen(start);
        char *dir = (char *)malloc(length + 1);
        if (!dir) return NULL;
        if (length) memcpy(dir, start, length);
        dir[length] = '\0';
        char *candidate = path_join(length ? dir : ".", name);
        free(dir);
        if (!candidate) return NULL;
        if (executable_file(candidate)) return candidate;
        free(candidate);
        if (!end) break;
        start = end + 1;
    }
    return NULL;
}

char *cfpkg_find_cfabric(const char *override_path, const char *argv0,
                         char *error, size_t error_size) {
    if (override_path && override_path[0]) {
        if (!executable_file(override_path)) {
            set_error(error, error_size, "cfabric executable not found: '%s'",
                      override_path);
            return NULL;
        }
        char *found = dup_string(override_path);
        if (!found) set_error(error, error_size, "out of memory");
        return found;
    }
    const char *env_path = getenv("CFABRIC");
    if (env_path && env_path[0]) {
        if (!executable_file(env_path)) {
            set_error(error, error_size,
                      "CFABRIC does not name an executable: '%s'", env_path);
            return NULL;
        }
        char *found = dup_string(env_path);
        if (!found) set_error(error, error_size, "out of memory");
        return found;
    }
    if (argv0 && strchr(argv0, '/')) {
        const char *slash = strrchr(argv0, '/');
        size_t dir_len = slash == argv0 ? 1 : (size_t)(slash - argv0);
        char *dir = (char *)malloc(dir_len + 1);
        if (!dir) {
            set_error(error, error_size, "out of memory");
            return NULL;
        }
        memcpy(dir, argv0, dir_len);
        dir[dir_len] = '\0';
        char *candidate = path_join(dir, "cfabric");
        free(dir);
        if (!candidate) {
            set_error(error, error_size, "out of memory");
            return NULL;
        }
        if (executable_file(candidate)) return candidate;
        free(candidate);
    }
    char *found = search_path("cfabric");
    if (found) return found;
    set_error(error, error_size,
              "cannot locate cfabric executable (use --cfabric or set CFABRIC)");
    return NULL;
}

int cfpkg_run_process(char *const argv[]) {
    pid_t pid = fork();
    if (pid < 0) {
        fprintf(stderr, "cfpkg: error: cannot start process: %s\n",
                strerror(errno));
        return -1;
    }
    if (pid == 0) {
        execvp(argv[0], argv);
        fprintf(stderr, "cfpkg: error: cannot execute '%s': %s\n", argv[0],
                strerror(errno));
        _exit(127);
    }
    int status = 0;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno == EINTR) continue;
        fprintf(stderr, "cfpkg: error: wait failed: %s\n", strerror(errno));
        return -1;
    }
    if (WIFEXITED(status)) return WEXITSTATUS(status);
    if (WIFSIGNALED(status)) return 128 + WTERMSIG(status);
    return 1;
}

int cfpkg_run_capture(char *const argv[], char **output, size_t *length) {
    return cfpkg_run_filter(argv, -1, output, length);
}

int cfpkg_run_filter(char *const argv[], int input_fd, char **output, size_t *length) {
    if (!output) return -1;
    *output = NULL;
    if (length) *length = 0;
    int fds[2];
    if (pipe(fds) != 0) {
        fprintf(stderr, "cfpkg: error: cannot create pipe: %s\n",
                strerror(errno));
        return -1;
    }
    pid_t pid = fork();
    if (pid < 0) {
        fprintf(stderr, "cfpkg: error: cannot start process: %s\n",
                strerror(errno));
        close(fds[0]);
        close(fds[1]);
        return -1;
    }
    if (pid == 0) {
        close(fds[0]);
        if (input_fd >= 0 && dup2(input_fd, STDIN_FILENO) < 0) _exit(127);
        if (input_fd > STDERR_FILENO) close(input_fd);
        if (dup2(fds[1], STDOUT_FILENO) < 0) _exit(127);
        close(fds[1]);
        execvp(argv[0], argv);
        fprintf(stderr, "cfpkg: error: cannot execute '%s': %s\n", argv[0],
                strerror(errno));
        _exit(127);
    }
    close(fds[1]);
    size_t cap = 256;
    size_t used = 0;
    char *buffer = (char *)malloc(cap);
    if (!buffer) {
        close(fds[0]);
        int st = 0;
        while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
        return -1;
    }
    for (;;) {
        if (used + 128 + 1 > cap) {
            size_t next = cap * 2;
            char *grown = (char *)realloc(buffer, next);
            if (!grown) {
                free(buffer);
                close(fds[0]);
                int st = 0;
                while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
                return -1;
            }
            buffer = grown;
            cap = next;
        }
        ssize_t got = read(fds[0], buffer + used, cap - used - 1);
        if (got < 0) {
            if (errno == EINTR) continue;
            close(fds[0]);
            free(buffer);
            while (waitpid(pid, NULL, 0) < 0 && errno == EINTR) {}
            return -1;
        }
        if (got == 0) break;
        used += (size_t)got;
    }
    buffer[used] = '\0';
    close(fds[0]);
    int status = 0;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno == EINTR) continue;
        free(buffer);
        return -1;
    }
    *output = buffer;
    if (length) *length = used;
    if (WIFEXITED(status)) return WEXITSTATUS(status);
    if (WIFSIGNALED(status)) return 128 + WTERMSIG(status);
    return 1;
}
