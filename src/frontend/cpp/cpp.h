/* C++ frontend (CF_FRONTEND_CPP): direct netlist-IR lowering.
 * Scope follows the manual subset first (types, iostream, control flow,
 * functions/overloads, arrays, pointers/references, struct/enum/union,
 * new/delete, C stdlib calls); class/templates/exceptions are diagnosed
 * as not-yet-supported rather than miscompiled. See docs/cpp.md. */
#ifndef CF_CPP_FRONTEND_H
#define CF_CPP_FRONTEND_H

#include "frontend/frontend.h"
#include "cfabric_ir.h"

#include <ctype.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

void cpp_compile_pipeline(const char *source, const char *path);

/* ---- shared types ---- */
#define CPP_MAX_DIMS 4
#define CPP_MAX_FIELDS 128
#define CPP_MAX_PARAMS 127

typedef struct CppExpr CppExpr;
typedef struct CppParam CppParam;
typedef struct CppStmt CppStmt;

typedef struct CppType {
    uint16_t base;        /* IR BaseType of the element/scalar */
    uint8_t ptr;          /* pointer depth */
    uint8_t is_ref;       /* T& (lowered as a pointer) */
    uint8_t ref_kind;     /* 0 none, 1 lvalue, 2 rvalue (&&) */
    uint8_t is_const;
    uint8_t is_volatile;
    uint8_t is_auto;      /* deduced from the initializer at lowering */
    int32_t struct_id;    /* own-struct index or -1 */
    int32_t member_class; /* class for member pointers, else -1 */
    int32_t template_param; /* >=0: template parameter index placeholder */
    uint8_t is_member_ptr;/* 0 none, 1 data member, 2 member function */
    uint8_t is_decayed;   /* pointer-to-subarray from array decay (size 8) */
    int32_t dims[CPP_MAX_DIMS];
    uint8_t ndims;
    CppExpr *size_expr;   /* unresolved array bound (std::array) */
    CppExpr *dt_expr;     /* decltype(expr): resolved at lowering */
    bool is_decltype_auto; /* decltype(auto): deduced from init/return */
    int fn_sig;           /* function-pointer signature index + 1, 0 = none */
    bool ptr_to_array;    /* int (*)[N]: pointer whose element is an array */
    bool is_nullptr_t;    /* std::nullptr_t / decltype(nullptr) */
    bool is_pack_expansion; /* Types... in a template argument list */
} CppType;

typedef struct {
    CppType ret;
    CppType params[CPP_MAX_PARAMS];
    int nparams;
    bool variadic;
    bool is_noexcept; /* noexcept function type (distinct type) */
} CppFnSig;

enum CppAccess { CPP_ACC_PUBLIC = 0, CPP_ACC_PRIVATE = 1, CPP_ACC_PROTECTED = 2 };

typedef struct CppField {
    char name[128];
    CppType type;
    uint32_t offset;
    uint32_t size;
    uint8_t access;       /* enum CppAccess */
    bool inherited;       /* copied in from a base class during layout */
    CppExpr *def_init;    /* default member initializer, if any */
} CppField;

typedef struct CppBase {
    int struct_id;
    uint8_t access;
    bool is_virtual;
    uint32_t offset;      /* subobject offset within the derived layout */
} CppBase;

typedef struct CppStruct {
    char name[256];
    CppField fields[CPP_MAX_FIELDS];
    int nfields;
    int method_ids[64];
    int nmethods;
    uint32_t size;
    uint32_t align;
    int ir_id;            /* TY_STRUCT_BASE + ir_id */
    bool is_union;
    bool is_class;
    bool is_vector;       /* builtin std::vector<vec_elem> */
    bool is_array;        /* builtin std::array<elem, N> (single field) */
    bool is_reviter;      /* builtin reverse-iterator wrapper { T *ptr; } */
    bool is_tpl_prototype; /* parsed template definition (not concrete) */
    bool from_incomplete_proto; /* instantiated while the prototype was
                                   only forward-declared (empty): dedup
                                   must supersede it once defined */
    bool is_function_builtin;   /* std::function<sig> maker */
    bool is_packaged_task;      /* std::packaged_task<sig> maker */
    bool is_bind_builtin;       /* std::bind result maker */
    bool is_memfn_builtin;      /* std::mem_fn result maker */
    bool is_refwrap;            /* std::reference_wrapper<T> maker */
    bool is_insert_iter;        /* back/front/insert/istream/ostream iterator maker (aux_int = kind 1..5) */
    bool is_ios;                /* std::ios / ios_base maker (stringstream layout + rdbuf) */
    bool is_streambuf;          /* std::basic_streambuf maker */
    bool is_sentry;             /* std::istream::sentry maker */
    bool is_fstream;            /* std::fstream family maker */
    bool is_unordered;          /* unordered_* seq maker */
    bool is_multi;              /* multiset/multimap seq maker */
    bool is_node_handle;        /* container node_type maker */
    int aux_int;                /* bind placeholder mask / mem_fn member value */
    int builtin_fn_sig;         /* fn-sig index + 1 for the above */
    int tpl_template;      /* template index if this is a concrete instantiation */
    int ntpl_args;
    CppType tpl_args[16];
    int64_t tpl_vals[16];
    bool is_string;       /* builtin std::string (data/size/capacity) */
    bool is_stringstream; /* builtin std::stringstream (string buf + pos) */
    bool is_quoted;       /* builtin std::quoted proxy */
    bool is_list;         /* builtin std::list (array-backed) */
    bool is_set;          /* builtin std::set (sorted array-backed) */
    bool is_map;          /* builtin std::map (sorted pair array) */
    bool is_forward_list; /* builtin std::forward_list (array-backed) */
    bool is_deque;          /* builtin std::deque (array-backed, vector layout) */
    bool is_queue;          /* builtin std::queue (deque layout) */
    bool is_stack;          /* builtin std::stack (deque layout) */
    bool is_priority_queue; /* builtin std::priority_queue (vector layout, descending) */
    bool is_initializer_list; /* builtin std::initializer_list (view) */
    bool is_bitset;       /* builtin std::bitset<N> (word array) */
    bool is_bitref;       /* builtin bitset proxy reference */
    bool is_typeinfo;     /* builtin std::type_info */
    int dep_proto;        /* dependent instantiation: proto struct, else -1 */
    int dep_tmpl_param;   /* dependent instantiation headed by template
                           * parameter pi (template-template param), else -1 */
    int parent_struct;    /* enclosing struct for nested classes, else -1 */
    CppExpr *dep_exprs[8];
    int ndep;
    int64_t aux_n;        /* bitset<N>: the N, or -1 when dependent */
    bool is_pair;         /* builtin std::pair (first/second) */
    bool is_complex;      /* builtin std::complex / _Complex (re/im fields) */
    bool is_valarray;     /* builtin std::valarray (vector layout) */
    bool is_final_spec;   /* declared with the final specifier */
    bool is_wconv;        /* builtin std::wstring_convert / wbuffer_convert */
    bool is_shared_ptr;   /* builtin std::shared_ptr (ptr+ctrl fields) */
    bool is_unique_ptr;   /* builtin std::unique_ptr (ptr field) */
    CppType sp_deleter;   /* unique_ptr deleter type (valid when sp_has_deleter) */
    bool sp_has_deleter;
    bool is_weak_ptr;     /* builtin std::weak_ptr (ptr+ctrl fields) */
    bool is_regex;        /* builtin std::regex */
    bool is_regex_traits; /* builtin std::regex_traits */
    bool is_match_results;/* builtin std::match_results */
    bool is_match_iter;   /* builtin match_results index iterator */
    bool is_sub_match;    /* builtin std::sub_match */
    bool is_enum_type;    /* enum type placeholder (syntax_option_type) */
    bool is_tuple;        /* builtin std::tuple (indexed fields) */
    CppType vec_elem;
    CppType vec_elem2;    /* pair second / map mapped type */
    int ns_id;            /* declaring namespace node */
    CppBase bases[16];
    int nbases;
    int dtor_fn;          /* destructor function index or -1 */
    bool has_virtual;     /* any virtual member (vptr needed at layout) */
    int vtable_off;       /* generated vtable global data offset or -1 */
    int vtable_gv;        /* GlobalVar index of the vtable or -1 */
    int vslot_fn[64];     /* resolved virtual slots: fn indices */
    int nvslot;
    bool vslots_done;
    char friends[16][128];
    int nfriends;
} CppStruct;

typedef struct CppConst {
    char name[192];
    int64_t value;
    int ns_id;
} CppConst;

/* namespace tree (node 0 = global) */
typedef struct CppNamespace {
    char name[128];       /* segment; anonymous: unique "_GLOBAL__N_k" */
    int parent;
    int alias_target;     /* namespace alias -> target node, else -1 */
    bool is_inline;
    bool is_anonymous;
} CppNamespace;

/* a recorded using-directive / using-declaration (TU scope) */
typedef struct CppUsing {
    int in_ns;            /* namespace the directive appears in */
    char qname[256];      /* target qualified name (canonical path) */
    bool is_namespace;    /* using namespace X vs using X::y */
} CppUsing;

/* expressions */
enum CppExprKind {
    CE_INT, CE_FLOAT, CE_CHAR, CE_STR, CE_IDENT, CE_BIN, CE_UN, CE_POST,
    CE_ASSIGN, CE_CALL, CE_INDEX, CE_MEMBER, CE_CAST, CE_TERN, CE_SIZEOF,
    CE_NEW, CE_DELETE, CE_SCOPE_IDENT, CE_INITLIST, CE_THIS, CE_MEMBERPTR,
    CE_THROW, CE_STMTEXPR, CE_TYPEID, CE_LAMBDA, CE_TRAITVAL,
    CE_REALPART, CE_IMAGPART, CE_NOEXCEPT, CE_FOLD, CE_ALIGNOF
};

typedef struct {
    char name[128];
    int mode;        /* 0 copy, 1 reference, 2 this copy, 3 this ref */
    CppExpr *init;   /* init-capture initializer, else NULL */
} CppLambdaCapture;

struct CppExpr {
    int kind;
    int line;
    int op;               /* token op for CE_BIN/CE_UN/CE_POST/CE_ASSIGN */
    char name[192];       /* identifier / member / gathered string bytes */
    size_t slen;
    int64_t ival;
    double fval;
    bool is_float;
    CppType type;         /* cast target / sizeof target */
    CppExpr *a, *b, *c;
    CppStmt *stmt;        /* CE_STMTEXPR block */
    CppExpr **args;
    int nargs;
    CppExpr **tpl_exprs;  /* explicit template value arguments (exprs) */
    CppType *tpl_args;    /* explicit template arguments (types) */
    int64_t *tpl_vals;    /* explicit template arguments (values) */
    uint8_t *tpl_is_value;
    int ntpl;
    int64_t extra;        /* array length for new[] */
    CppType probe_type;   /* memoized noemit-probe type (see probe_expr_type) */
    bool probe_cached;
    bool parenthesized;   /* came from ( expr ): not an id-expression */
    bool pack_expansion;  /* expr... in a call argument list */
    bool copy_list;       /* CE_INITLIST from copy-list-init (`= {...}`) */
    /* lambda definition (CE_LAMBDA) */
    CppLambdaCapture *lam_caps;
    int nlam_caps;
    int lam_default;      /* 0 none, 1 copy, 2 reference */
    CppParam *lam_params;
    int nlam_params;
    bool lam_variadic;
    bool lam_mutable;
    CppType lam_ret;
    bool lam_has_ret;
    int lam_sid;          /* closure struct id cache, -1 = none */
    int lam_fn;           /* operator() fn index cache, -1 = none */
};

/* statements */
enum CppStmtKind {
    CS_BLOCK, CS_DECL, CS_EXPR, CS_IF, CS_WHILE, CS_DO, CS_FOR,
    CS_SWITCH, CS_CASE, CS_BREAK, CS_CONTINUE, CS_RETURN, CS_EMPTY,
    CS_LABEL, CS_USING, CS_GOTO, CS_TRY, CS_CATCH, CS_THROW, CS_STATIC_ASSERT
};

typedef struct CppDeclarator CppDeclarator;
struct CppDeclarator {
    char name[128];
    CppType type;
    CppExpr *init;        /* NULL, CE_INITLIST, or a scalar/string init */
    CppExpr **ctor_args;  /* direct-initialisation argument list, if any */
    int nctor_args;
    CppExpr *size_exprs[CPP_MAX_DIMS];
    bool is_static;
    bool is_ref;          /* deduced from parsed declarator (&) */
    char sb_temp[128];    /* structured binding: hidden temp name */
    int sb_index;         /* structured binding: element index */
};

struct CppStmt {
    int kind;
    int line;
    CppStmt **body;
    int nbody;
    CppExpr *expr;        /* condition / return value / switch value */
    CppExpr *expr2;       /* for-init expression */
    CppStmt *s1, *s2, *s3;
    CppDeclarator *decls;
    int ndecls;
    int64_t case_value;   /* CS_CASE */
    bool case_is_default;
    bool is_range_for;    /* CS_FOR: decls[0] is the loop variable */
    char label[128];
    char using_qname[256]; /* CS_USING target */
    bool using_is_namespace;
};

struct CppParam {
    char name[128];
    CppType type;
    CppExpr *deflt;
};

typedef struct CppCtorInit {
    char field[128];
    CppExpr *expr;        /* NULL for a braced member initializer list */
    CppExpr **args;
    int nargs;
} CppCtorInit;

typedef struct CppFunction {
    char name[128];
    char ns[256];
    bool is_method;
    bool is_ctor;
    bool is_inherited_ctor; /* synthesized by using Base::Base; */
    bool is_deleted;        /* = delete */
    bool is_tpl_prototype; /* parsed template definition (not concrete) */
    int tpl_template;      /* template index if concrete instantiation */
    int ntpl_args;
    CppType tpl_args[16];
    int64_t tpl_vals[16];
    int this_struct;      /* struct index for methods/ctors, else -1 */
    int ns_id;            /* declaring namespace node */
    uint8_t access;       /* enum CppAccess for members */
    bool is_virtual;
    bool is_static_member;
    bool is_conversion;   /* operator T() */
    bool is_noexcept;     /* declared noexcept */
    bool is_const_method; /* const-qualified member function */
    bool is_explicit_spec;/* explicit template specialization */
    bool is_lambda_op;    /* synthesized lambda operator() */
    CppLambdaCapture *lam_caps;
    int nlam_caps;
    uint8_t linkage;      /* 0 external, 1 internal (static/anon-ns), 2 inline */
    CppType ret;
    CppParam params[CPP_MAX_PARAMS];
    int nparams;
    bool variadic;
    CppStmt *body;
    int core;             /* IR core id, -1 until registered */
    int extern_id;        /* declared-but-undefined: extern symbol id or -1 */
    bool defined;
    bool defaulted;       /* = default (trivial body) */
    CppCtorInit ctor_inits[32];
    int nctor_inits;
    char mangled[1024];
} CppFunction;

typedef struct CppGlobal {
    char name[128];
    char ns[256];
    CppType type;
    CppExpr *init;
    CppExpr **ctor_args;
    int nctor_args;
    CppExpr *size_exprs[CPP_MAX_DIMS];
    bool is_static;
    bool is_thread_local; /* thread_local specifier (storage currently ordinary) */
    bool allocated;       /* storage already reserved (cloned statics) */
    bool dyn_init;        /* non-constant init constructed in init core */
    int ns_id;
    int struct_id;        /* static data member: owning struct, else -1 */
    int var_tmpl;         /* variable-template instantiation: template idx, else -1 */
    int var_owner;        /* owning struct for member var templates, else -1 */
    int var_nargs;
    CppType var_args[8];
    int64_t var_vals[8];
    uint32_t off;
    uint32_t size;
    char mangled[1024];
} CppGlobal;

typedef struct CppTypedef {
    char name[128];
    CppType type;
    int ns_id;
} CppTypedef;

#define CPP_MAX_TPL_PARAMS 16
typedef struct CppTemplate {
    bool is_class;
    char name[128];
    int ns_id;
    char param_names[CPP_MAX_TPL_PARAMS][128];
    int param_is_value[CPP_MAX_TPL_PARAMS]; /* 1 = non-type (integral) */
    int param_is_tpl[CPP_MAX_TPL_PARAMS];   /* 1 = template-template parameter */
    int param_is_pack[CPP_MAX_TPL_PARAMS];  /* 1 = parameter pack */
    CppType param_defaults[CPP_MAX_TPL_PARAMS];
    bool has_param_default[CPP_MAX_TPL_PARAMS];
    CppExpr *param_value_exprs[CPP_MAX_TPL_PARAMS];
    int nparams;
    int proto_struct;     /* class templates: prototype struct index */
    /* partial/explicit specializations of this class template */
    int spec_protos[32];
    CppType spec_patterns[32][4];
    int spec_npatterns[32];
    int spec_nparams[32];
    bool spec_is_value[32][4];
    char spec_param_names[32][4][128];
    int nspecs;
    /* variable-template partial specializations (spec_protos[si] is
     * the prototype global index; patterns unify against use args) */
    int var_nspecs;
    uint8_t var_spec_pat_isval[32][4];
    CppExpr *var_spec_pat_exprs[32][4];
    CppType var_spec_defaults[32][4];
    bool var_spec_hasdef[32][4];
    /* fixed enclosing-class arguments (class-spec partial specs) */
    CppType var_spec_class_args[32][4];
    int64_t var_spec_class_vals[32][4];
    uint8_t var_spec_class_isval[32][4];
    int var_spec_class_nargs[32];
    int member_of;        /* member templates: declaring struct, else -1 */
    int member_param_base; /* tpl_active offset where our params started */
    CppFunction proto_fn; /* function templates: prototype signature+body */
    bool is_variable;     /* variable template */
    int proto_global;     /* variable templates: prototype global index */
    int var_owner;        /* member variable templates: owning struct, else -1 */
} CppTemplate;

typedef struct {
    char name[256];
    CppExpr *expr;
} CppPendingConst;

typedef struct CppTU {
    CppExpr **deferred_asserts; /* static_asserts containing noexcept() */
    int ndef_assert, def_assert_cap;
    CppFunction *fns;
    int nfn, fn_cap;
    CppFnSig *fn_sigs;
    int nfn_sig, fn_sig_cap;
    CppGlobal *globals;
    int nglobal, global_cap;
    CppStruct *structs;
    int nstruct, struct_cap;
    CppTypedef *typedefs;
    int ntypedef, typedef_cap;
    CppConst *consts;
    int nconst, const_cap;
    CppNamespace *namespaces;
    int nnamespace, namespace_cap;
    int anon_counter;
    int parse_cur_ns;     /* node id during parsing (for scoped lookup) */
    CppUsing *usings;
    int nusing, using_cap;
    CppPendingConst *pending_consts;
    int npending_const, pending_const_cap;
    CppTemplate *templates;
    int ntemplate, template_cap;
} CppTU;

/* arena */
void *cpp_alloc(size_t size);
void cpp_arena_reset(void);
char *cpp_strdup_range(const char *start, size_t len);
void cpp_die(int line, const char *fmt, ...) __attribute__((noreturn));

/* lexer (cpp_lex.c): token stream with #, macros, conditionals */
enum CppTokOp {
    TOP_EOF = 0, TOP_INT, TOP_FLOAT, TOP_CHAR, TOP_STR, TOP_IDENT,
    TOP_LPAREN, TOP_RPAREN, TOP_LBRACE, TOP_RBRACE, TOP_LBRACK, TOP_RBRACK,
    TOP_SEMI, TOP_COMMA, TOP_DOT, TOP_COLON, TOP_QUEST, TOP_PLUS, TOP_MINUS,
    TOP_STAR, TOP_SLASH, TOP_PERCENT, TOP_AMP, TOP_PIPE, TOP_CARET, TOP_TILDE,
    TOP_BANG, TOP_ASSIGN, TOP_LT, TOP_GT, TOP_ARROW, TOP_INC, TOP_DEC,
    TOP_LSHIFT, TOP_RSHIFT, TOP_LE, TOP_GE, TOP_EQ, TOP_NE, TOP_LAND, TOP_LOR,
    TOP_PLUSEQ, TOP_MINUSEQ, TOP_STAREQ, TOP_SLASHEQ, TOP_PERCENTEQ,
    TOP_AMPEQ, TOP_PIPEEQ, TOP_CARETEQ, TOP_LSHIFTEQ, TOP_RSHIFTEQ,
    TOP_COLONCOLON, TOP_ELLIPSIS
};

typedef struct CppTok {
    int kind;
    int line;
    int64_t ival;
    double fval;
    char text[256];       /* identifier or string bytes (slen bytes) */
    size_t slen;
    bool unsigned_lit;
    bool imag_lit;        /* imaginary literal suffix i/j */
} CppTok;

void cpp_lex_init(const char *source, const char *path);
CppTok cpp_next_token(void);
bool cpp_lex_at_eof(void);

/* parser (cpp_parse.c) */
void cpp_parse_tu(const char *path, CppTU *tu);
CppType cpp_type_scalar(uint16_t base);
uint32_t cpp_type_size(const CppType *t);
uint32_t cpp_type_align(const CppType *t);
int cpp_struct_find(CppTU *tu, const char *name);
int64_t cpp_const_lookup(CppTU *tu, const char *name, bool *found);
/* namespace tree helpers (cpp_parse.c) */
int cpp_ns_create(CppTU *tu, int parent, const char *name, bool is_inline, bool is_anonymous);
int cpp_ns_resolve(CppTU *tu, const char *qname, int from_ns);
void cpp_ns_path(CppTU *tu, int ns_id, char *out, size_t cap, bool for_mangle);
void cpp_ns_name(CppTU *tu, int ns_id, const char *name, char *out, size_t cap);
void cpp_qualify(char *out, size_t cap, const char *scope, const char *name);
void cpp_member_name(CppTU *tu, int sid, const char *member, char *out, size_t cap, bool with_ns);
bool cpp_name_matches(const char *full, const char *scope, const char *name);
int cpp_ns_parent(CppTU *tu, int ns_id);
void cpp_mangle_function(const CppFunction *fn, char *out, size_t cap);
void cpp_mangle_global(const CppGlobal *g, char *out, size_t cap);

int cpp_make_vector_struct_for(CppType elem);
int cpp_make_pair_struct_for(CppType first, CppType second);
int cpp_make_tuple_struct_for(CppType *elems, int n);
int cpp_make_seq_struct_for(CppType elem, int kind);
int cpp_make_bitset_struct_for(int64_t n);
int cpp_make_string_struct_for(void);
int cpp_trait_compute(const char *n, const CppType *a);
int cpp_make_trait_struct_same_for(CppType a1, CppType a2);
int cpp_make_stringstream_struct_for(void);
int cpp_make_quoted_struct_for(void);
int cpp_bitref_struct_id(void);
int cpp_make_typeinfo_struct_for(void);
int cpp_make_reviter_struct_for(CppType elem);
int cpp_make_array_struct_for(CppType elem, int64_t n);
int cpp_instantiate_class_template(int tmpl_idx, CppType *args, int64_t *vals, int nargs);
int cpp_find_function_template(const char *plain_name);
CppType cpp_subst_template_type(CppType t, int tmpl_idx, CppType *args, int64_t *vals, int nargs);
int cpp_instantiate_function_template(int tmpl_idx, CppType *args, int64_t *vals, int nargs);
int cpp_find_class_template(const char *qname);
int cpp_find_function_template(const char *plain_name);

/* lowering (cpp_lower.c) */
void cpp_lower_tu(CppTU *tu, const char *path);
bool cpp_const_eval_expr(CppExpr *e, int64_t *out);

#endif
