#ifndef CFPKG_UTIL_H
#define CFPKG_UTIL_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

/* Longest path cfpkg builds in a fixed buffer.  Paths longer than this are
 * rejected instead of sizing a stack frame from user input. */
#define CFPKG_PATH_MAX 4096

#ifdef _WIN32
/* Win32 rename() refuses to replace an existing destination; cfpkg's atomic
 * writers expect POSIX replacement semantics. */
int cfpkg_win_rename(const char *from, const char *to);
#define rename cfpkg_win_rename
intptr_t cfpkg_win_spawnvp(int mode, const char *cmd, char *const *argv);
#define _spawnvp cfpkg_win_spawnvp
#endif

/* Reads a whole file and appends a NUL terminator. Caller frees *data. */
int cfpkg_read_file(const char *path, char **data, size_t *length,
                    char *error, size_t error_size);
int cfpkg_write_file(const char *path, const char *data, size_t length,
                     char *error, size_t error_size);
/* Writes a file via a temporary sibling and atomic rename. */
int cfpkg_write_file_atomic(const char *path, const char *data, size_t length,
                            char *error, size_t error_size);
int cfpkg_mkdir_p(const char *path, char *error, size_t error_size);
/* Removes a file or directory recursively. A missing path succeeds. */
int cfpkg_remove_tree(const char *path, char *error, size_t error_size);

int cfpkg_path_exists(const char *path);
int cfpkg_is_regular_file(const char *path);
int cfpkg_is_directory(const char *path);

/* Prefer cfpkg.toml for new packages and when both manifests exist.
 * Preserve an existing cfabric.toml on edits and forced imports. */
const char *cfpkg_manifest_name(const char *dir);

/* Finds the nearest ancestor directory containing either package manifest. Returns an
 * allocated absolute directory path, or NULL with error set. */
char *cfpkg_find_package_root(char *error, size_t error_size);

/* Resolves the cfabric executable: --cfabric, $CFABRIC, sibling of argv0,
 * then PATH. Returns an allocated path, or NULL with error set. */
char *cfpkg_find_cfabric(const char *override_path, const char *argv0,
                         char *error, size_t error_size);

/* Runs argv[0] with inherited stdio and returns its exit status (128+signal
 * when killed), or -1 if the process could not be started. */
int cfpkg_run_process(char *const argv[]);

/* Like cfpkg_run_process, but also captures the child's stderr into a
 * malloc'd NUL-terminated buffer while forwarding it to stderr unchanged.
 * Used by providers to classify deterministic failures and cache them. */
int cfpkg_run_process_capture_stderr(char *const argv[], char **output,
                                     size_t *length);

/* Print argv as a safely single-quoted shell command. Used by command tracing
 * (CFPKG_TRACE_COMMANDS=1) and failure diagnostics so any frontend build can
 * be reproduced outside cfpkg. */
void cfpkg_print_command(FILE *out, char *const argv[]);
int cfpkg_trace_commands_enabled(void);

/* Runs argv[0] capturing its stdout into a malloc'd NUL-terminated buffer
 * (stderr stays inherited). Returns the exit status or -1 on tool failure. */
int cfpkg_run_filter(char *const argv[], int input_fd, char **output, size_t *length);
int cfpkg_run_capture(char *const argv[], char **output, size_t *length);

#ifdef _WIN32
/* The UCRT/msvcrt snprintf entry points fault in CFabric PE images
 * (no CRT startup runs first).  cfpkg therefore formats through its
 * own implementation on Windows (util.c). */
int cfpkg_win_snprintf(char *dst, size_t cap, const char *fmt, ...);
#define snprintf cfpkg_win_snprintf
#endif

#endif
