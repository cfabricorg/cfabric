#ifndef CF_SAFE_POLICY_H
#define CF_SAFE_POLICY_H

#include <stdio.h>
#include <stdbool.h>
#include <stddef.h>

/* Safe-compile host policy (see docs/safe-compile.md).
 *
 * When enabled, compilation may not run the generated program, spawn a
 * host tool, dlopen a fresh library, read the process environment or
 * read from outside the roots registered with cf_safe_add_root().
 * The embeddable image library (CF_EMBED) is hosted by a process that
 * owns those resources already, so the policy is a no-op there. */
#if defined(CF_EMBED) && CF_EMBED

#define cf_safe_open(path) open(path, O_RDONLY)
#define cf_safe_fopen(path) fopen(path, "rb")
static inline bool cf_safe_enabled(void) { return false; }
static inline void cf_safe_add_root(const char *path) { (void)path; }
static inline void cf_safe_add_input(const char *path) { (void)path; }
static inline bool cf_safe_read_allowed(const char *path) { (void)path; return true; }
static inline int cf_safe_check_read(const char *path, const char *what, int line) {
    (void)path; (void)what; (void)line; return 1;
}
static inline int cf_safe_check_exec(const char *tool) { (void)tool; return 1; }
static inline int cf_safe_check_load(const char *name) { (void)name; return 1; }
static inline int cf_safe_check_output(const char *path) { (void)path; return 1; }
static inline char *cf_safe_getenv(const char *name) { (void)name; return NULL; }

#else

#include <stdlib.h>

int cf_safe_open(const char *path);
FILE *cf_safe_fopen(const char *path);
bool cf_safe_enabled(void);
/* Register a directory below which source reads may go. The
 * path is canonicalized at registration; a nonexistent root is an error
 * while safe mode is on and a no-op otherwise. */
void cf_safe_add_root(const char *path);
/* Register an input file: its canonical path becomes a denied output and
 * its parent directory becomes an allowed root. */
void cf_safe_add_input(const char *path);
/* Non-fatal read check (safe for existence probes). */
bool cf_safe_read_allowed(const char *path);
/* Fatal read check: cf_die()s when the path is outside every root. */
int cf_safe_check_read(const char *path, const char *what, int line);
/* Fatal checks for spawning a host tool or dlopening a library. */
int cf_safe_check_exec(const char *tool);
int cf_safe_check_load(const char *name);
/* Fatal when the output path names a registered input file. */
int cf_safe_check_output(const char *path);
/* getenv() that returns NULL in safe mode, keeping compilation
 * deterministic and independent of the host environment. */
static inline char *cf_safe_getenv(const char *name) {
    return cf_safe_enabled() ? NULL : getenv(name);
}
int cf_safe_apply(const char *const *roots, int n_roots, int enabled);
void cf_safe_release(void);

#endif /* CF_EMBED */
#endif /* CF_SAFE_POLICY_H */
