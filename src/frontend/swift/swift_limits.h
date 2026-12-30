#ifndef CF_SWIFT_LIMITS_H
#define CF_SWIFT_LIMITS_H

/* Fixed storage bounds of the direct-IR Swift subset. Keeping them in one
 * place makes every limiter and generated check use the same numbers. */
#define SW_MAX_FIELDS 16
#define SW_MAX_CLASS_FIELDS 64
/* Keep ordinary tuples and class layouts independent of record arity.
 * Wide values can exceed the direct call ABI and travel indirectly. */
#define SW_MAX_WIRES 768
#define SW_MAX_STRUCT_FIELDS 64
#define SW_MAX_TYPES 4096
#define SW_MAX_STRUCTS 1024
#define SW_MAX_ENUMS 512
#define SW_MAX_ENUM_CASES SW_MAX_STRUCT_FIELDS
#define SW_MAX_FUNCS 1024
#define SW_FUNCTION_NAME_SIZE 96
#define SW_QUALIFIED_NAME_SIZE 96
#define SW_MAX_C_MODULES 16
#define SW_MAX_C_CONSTANTS 256
#define SW_MAX_STATIC_LETS 512
#define SW_MAX_GENERICS 512
#define SW_MAX_GEN_PARAMS 4
#define SW_MAX_GEN_INSTANCES 64
#define SW_MAX_GEN_TYPES 128
#define SW_MAX_GEN_TYPE_INST 64
#define SW_MAX_ASSOCS 4
#define SW_MAX_TYPEALIASES 4
#define SW_MAX_MODULE_ALIASES 64
#define SW_MAX_CONSTRAINTS 4
#define SW_MAX_CLASSES 128
#define SW_MAX_CLASS_METHODS 256
#define SW_MAX_METHODS 16
#define SW_MAX_STRUCT_METHODS 64
#define SW_MAX_PROTOCOLS 256
#define SW_MAX_PROTO_METHODS 8
#define SW_MAX_PROTO_INSTANCE_METHODS 64
#define SW_MAX_ACTORS 64
#define SW_MAX_ACTOR_FIELDS 64
#define SW_MAX_ACTOR_METHODS 192
#define SW_MAX_ACTOR_NESTED 128
#define SW_MAX_ACTOR_INSTANCES 4
#define SW_MAX_ACTOR_TOTAL 8
#define SW_MAX_PROTO_PROPS 16
#define SW_MAX_ARRAY 64
#define SW_MAX_STRING 64
#define SW_MEDIUM_STRING 1024
#define SW_MAX_LONG_STRING 8192
#define SW_RETBUF_WORDS (SW_MAX_WIRES * 2)
#define SW_ACTOR_DEPTH 8
/* Eight async-let sites plus one synchronous wait can have nine 3-word
 * replies in flight; 32 words leaves room to post all of them before main
 * starts draining, so request backpressure cannot deadlock on a full reply. */
#define SW_REPLY_DEPTH 32
#define SW_MAX_PENDING 8
#define SW_ACTOR_STOP 0x7FFFFFFF
#define SW_MAX_VARS 128
#define SW_MAX_BREAK 16
#define SW_ARENA_WORDS 512
#define SW_MAX_GEN_EQS 8
/* S10a/S10b: immutable arena blocks for String/[Int] stored fields and enum
 * payloads. Dynamic allocation only reserves the live element count, so a
 * modest pool covers many field writes and copies within the bounded subset. */
#define SW_FIELD_ARENA_WORDS 16384
#define SW_TAG_CLASS_BASE  1
#define SW_TAG_STRUCT_BASE (SW_TAG_CLASS_BASE + SW_MAX_CLASSES)
#define SW_TAG_ENUM_BASE   (SW_TAG_STRUCT_BASE + SW_MAX_STRUCTS)
#define SW_SWPAT_MAX 64
#define SW_MAX_BINDS 64
#define SW_SWIFT_TYPE_INT 0
#define SW_SWIFT_TYPE_BOOL 1
#define SW_SWIFT_TYPE_STRING 2
#define SW_TYPE_NIL       (-1)
#define SW_TYPE_INVALID   (-2)
#define SW_TYPE_SOME      (-3)
#define SW_TYPE_DOT_NONE  (-4)
#define SW_TYPE_VOID      (-5)
#define SW_TYPE_EMPTY_DICT (-6)
#define SW_TYPE_EMPTY_ARRAY (-7)
#define SW_MAX_NESTING 64

#endif /* CF_SWIFT_LIMITS_H */
