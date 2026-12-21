#ifndef CFRT_PYHOST_CORE_H
#define CFRT_PYHOST_CORE_H

#include <stdint.h>

typedef int64_t (*CfRtPyJitFn)(const char *src, const char *fn_name,
                               int *out_arity, uint32_t *out_fp_mask, int *out_ret_fp);

/* Dynamically loads libpython via dlopen() (zero compile-time Python.h dep)
 * and initializes an embedded CPython interpreter. Returns 0 on success. */
int cfrt_py_init(const char *libpython_path, const char *site_packages_dir);

/* Optional production controls (call before cfrt_py_install_autojit). */
void cfrt_py_set_allowlist(const char *csv);
void cfrt_py_set_stats_json(int enable);

/* Installs the CFabric auto-JIT import/call hook into the embedded interpreter.
 * `jit_fn` compiles an eligible Python function source string directly to
 * native machine code and returns its executable address (or 0 to fall back). */
int cfrt_py_install_autojit(CfRtPyJitFn jit_fn, int threshold, int scan_all, int show_stats);

/* Executes a Python source string or script file in __main__. Returns 0 on success. */
int cfrt_py_exec(const char *source);
int cfrt_py_exec_file(const char *path, int argc, const char **argv);

/* Prints auto-JIT statistics if enabled and finalizes CPython. */
void cfrt_py_finalize(void);

#endif
