#ifndef CF_FRONTEND_CONFIG_H
#define CF_FRONTEND_CONFIG_H

#ifndef CF_FRONTEND_C
#define CF_FRONTEND_C 1
#endif
#ifndef CF_FRONTEND_CHECKED_C
#define CF_FRONTEND_CHECKED_C CF_FRONTEND_C
#endif
#ifndef CF_FRONTEND_FAB
#define CF_FRONTEND_FAB CF_FRONTEND_C
#endif
#ifndef CF_FRONTEND_VALA
#define CF_FRONTEND_VALA 1
#endif
#ifndef CF_FRONTEND_V
#define CF_FRONTEND_V 1
#endif
#ifndef CF_FRONTEND_TYPED_FORTH
#define CF_FRONTEND_TYPED_FORTH CF_FRONTEND_C
#endif
/* Micro-tier frontends: TypeScript, Lisp and Swift are direct-to-IR micro
 * frontends; legacy micro_*.c translators lower to C99. CF_FRONTEND_* names
 * remain aliases so embedders and existing compile flags keep working. */
#ifndef CF_MICRO_TS
# ifdef CF_FRONTEND_TS
#  define CF_MICRO_TS CF_FRONTEND_TS
# else
#  define CF_MICRO_TS 1
# endif
#endif
#ifndef CF_FRONTEND_TS
#define CF_FRONTEND_TS CF_MICRO_TS
#endif
#ifndef CF_MICRO_LISP
# ifdef CF_FRONTEND_LISP
#  define CF_MICRO_LISP CF_FRONTEND_LISP
# else
#  define CF_MICRO_LISP CF_FRONTEND_C
# endif
#endif
#ifndef CF_FRONTEND_LISP
#define CF_FRONTEND_LISP CF_MICRO_LISP
#endif
#ifndef CF_MICRO_SWIFT
# ifdef CF_FRONTEND_SWIFT
#  define CF_MICRO_SWIFT CF_FRONTEND_SWIFT
# else
#  define CF_MICRO_SWIFT CF_FRONTEND_C
# endif
#endif
#ifndef CF_FRONTEND_SWIFT
#define CF_FRONTEND_SWIFT CF_MICRO_SWIFT
#endif
#ifndef CF_MICRO_LEGACY
# ifdef CF_LEGACY_MICRO
#  define CF_MICRO_LEGACY CF_LEGACY_MICRO
# else
#  define CF_MICRO_LEGACY CF_FRONTEND_C
# endif
#endif
#ifndef CF_LEGACY_MICRO
#define CF_LEGACY_MICRO CF_MICRO_LEGACY
#endif

#endif
