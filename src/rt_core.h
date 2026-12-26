#ifndef CF_RT_CORE_H
#define CF_RT_CORE_H

#include <stdint.h>

/* CORE runtime capabilities.
 *
 * An INLINE or PORT capability is netlist nodes and reaches every backend. A
 * CORE capability is the opposite: the catalog holds C source, the compiler
 * compiles that source with its own frontend, and the result is bound into the
 * image. It exists for runtimes the netlist cannot carry (reference counting,
 * hash tables, parsing) and it is native-only by construction: there is no link
 * step on --verilog.
 *
 * Hosts compile the unit:
 *   - the single-TU JIT, where cf_rt_core_prepare() or the group variants
 *     compile catalog text into the slab ahead of the program and bind it
 *     with cf_add_symbol();
 *   - --exe, where supported hosted targets link it in-process with the
 *     program (in-memory object/snapshot merge or CORE-source fusion, with the
 *     external host link line as the fallback), and --link, where it is one
 *     more translation unit in the in-process link and the finalizer resolves
 *     the recorded relocations.
 *
 * The capability text is fixed and lives in the catalog, so a failure here is a
 * compiler bug, never a user's syntax error. */

/* 1 when `source` names any CORE capability. */
int cf_rt_core_used(const char *source);

/* One translation unit holding the source of every CORE capability `source`
 * names, or NULL when it names none. Caller frees. */
char *cf_rt_core_unit_text(const char *source);

/* The same unit, built from what the in-process link still has unresolved
 * rather than from source text: a capability with a pending relocation and no
 * definition. NULL when the link needs nothing (or the program defined it
 * itself). Caller frees. */
char *cf_rt_core_link_text(void);

/* The LOWERED bodies a program names, concatenated for appending to its own
 * translation unit, or NULL. */
char *cf_rt_cap_lowered_text(const char *source);

/* One translation unit holding every CORE capability in a group, or NULL when
 * the group has none. This is how a frontend-owned runtime is selected: a TS
 * program calls its helpers by name, so there is no token to scan for. */
char *cf_rt_core_group_text(int group);

/* Several CORE groups compiled into one unit (bit mask of 1u << group).
 * Frontend-owned runtimes such as Wren native select only the groups they need;
 * hosted in-process links use the same selection for their embedded CORE text. */
char *cf_rt_core_groups_text(uint32_t groups);

/* A reduced translation unit for a frontend-owned runtime group: only the
 * capability sources that define/transitively depend on `symbols` (the
 * unresolved extern names from the compiled program). NULL when nothing in the
 * group matches. Used by in-process hosted object linking to keep AOT binaries
 * compact without relying on the system linker's --dead_strip. */
char *cf_rt_core_symbols_text(int group, const char *const *symbols, int nsymbols);

/* Multi-group reduced translation unit: selects only capability sources
 * across the groups in `groups` (bit mask of 1u << group) that define or
 * transitively depend on `symbols`. Emits each used group's prelude at most
 * once. Returns NULL when nothing matches. Caller frees. */
char *cf_rt_core_symbols_groups_text(uint32_t groups,
                                     const char *const *symbols, int nsymbols);

/* Compile and bind every CORE capability `source` uses, for the single-TU JIT.
 * Returns the number of capabilities bound (0 when the program uses none).
 * `unit_name` names the unit in diagnostics. */
int cf_rt_core_prepare(const char *source, const char *unit_name);

/* The same, for a whole group (see cf_rt_core_group_text). */
int cf_rt_core_prepare_group(int group, const char *unit_name);

/* The same, for a bit mask of groups compiled as one unit. */
int cf_rt_core_prepare_groups(uint32_t groups, const char *unit_name);

/* The same, pruned to only the capabilities that define or transitively
 * depend on `symbols` across `groups`. */
int cf_rt_core_prepare_symbols(uint32_t groups, const char *const *symbols,
                               int nsymbols, const char *unit_name);

/* True when the current target can host a CORE capability: it needs machine
 * code and a link step, so the native targets qualify and nothing else does. */
#ifdef CF_EMBED
static inline int cf_rt_core_available(void) { return 0; }
#else
int cf_rt_core_available(void);

/* Nanoseconds spent compiling runtime units in this invocation. */
int64_t cf_rt_core_ns(void);
#endif

/* The driver's verdict, for the cases the target alone cannot decide: `-c`
 * writes one object and a CORE capability is a second one, while on Mach-O an
 * --exe is compiled as an object and looks identical in the flags. Call before
 * compiling. */
void cf_rt_core_set_supported(int on);

/* Compile a second translation unit after the ELF writer has saved the
 * program. The writer appends its relocations to the same image. */
void cf_rt_core_compile_elf(const char *unit);

#endif
