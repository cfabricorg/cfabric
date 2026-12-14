#ifndef CF_RT_CORE_H
#define CF_RT_CORE_H

/* CORE runtime capabilities.
 *
 * An INLINE or PORT capability is netlist nodes and reaches every backend. A
 * CORE capability is the opposite: the catalog holds C source, the compiler
 * compiles that source with its own frontend, and the result is bound into the
 * image. It exists for runtimes the netlist cannot carry (reference counting,
 * hash tables, parsing) and it is native-only by construction: there is no link
 * step on --verilog.
 *
 * `cf_rt_core_prepare()` runs before a program is compiled. It finds the CORE
 * capabilities the source names, compiles their concatenated source as one
 * translation unit, and registers each entry point so the program's calls
 * resolve to it. The capability text is fixed and lives in the catalog, so a
 * failure here is a compiler bug, never a user's syntax error. */

/* Compile and bind every CORE capability `source` uses. Returns the number of
 * capabilities bound (0 when the program uses none). `unit_name` names the
 * source in diagnostics. */
int cf_rt_core_prepare(const char *source, const char *unit_name);

/* True when the current target can host a CORE capability: it needs machine
 * code and a link step, so only the native hosted JIT qualifies today. */
int cf_rt_core_available(void);

#endif
