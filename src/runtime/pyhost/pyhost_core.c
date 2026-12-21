#define _POSIX_C_SOURCE 200809L

#include "pyhost_core.h"

#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Minimal Stable-ABI (abi3) CPython entry points loaded via dlopen().
 * Avoids any compile-time <Python.h> dependency and works across 3.9 - 3.15+. */
typedef struct CfPyObj {
    intptr_t ob_refcnt;
    void *ob_type;
} CfPyObj;

typedef struct CfPyMethodDef {
    const char *ml_name;
    void *ml_meth;
    int ml_flags;
    const char *ml_doc;
} CfPyMethodDef;

#define CF_PY_METH_FASTCALL 0x0080

typedef void (*FnPyInitializeEx)(int);
typedef int (*FnPyRunSimpleString)(const char *);
typedef int (*FnPyFinalizeEx)(void);
typedef CfPyObj *(*FnPyCFunctionNewEx)(CfPyMethodDef *, CfPyObj *, CfPyObj *);
typedef CfPyObj *(*FnPyCapsuleNew)(void *, const char *, void (*)(CfPyObj *));
typedef void *(*FnPyCapsuleGetPointer)(CfPyObj *, const char *);
typedef long long (*FnPyLongAsLongLong)(CfPyObj *);
typedef CfPyObj *(*FnPyLongFromLongLong)(long long);
typedef double (*FnPyFloatAsDouble)(CfPyObj *);
typedef CfPyObj *(*FnPyFloatFromDouble)(double);
typedef const char *(*FnPyUnicodeAsUTF8)(CfPyObj *);
typedef CfPyObj *(*FnPyUnicodeFromString)(const char *);
typedef CfPyObj *(*FnPyTupleNew)(intptr_t);
typedef int (*FnPyTupleSetItem)(CfPyObj *, intptr_t, CfPyObj *);
typedef CfPyObj *(*FnPyObjectCall)(CfPyObj *, CfPyObj *, CfPyObj *);
typedef void (*FnPyIncRef)(CfPyObj *);
typedef void (*FnPyDecRef)(CfPyObj *);
typedef void (*FnPyErrClear)(void);
typedef void *(*FnPyErrOccurred)(void);

static void *s_py_lib = NULL;
static FnPyInitializeEx s_Py_InitializeEx = NULL;
static FnPyRunSimpleString s_PyRun_SimpleString = NULL;
static FnPyFinalizeEx s_Py_FinalizeEx = NULL;
static int s_show_stats = 0;
static int s_stats_json = 0;
static int s_autojit_installed = 0;
static const char *s_allowlist = NULL;
static uint64_t s_overflow_fallbacks = 0;

void cfrt_py_set_allowlist(const char *csv) {
    s_allowlist = (csv && csv[0]) ? csv : NULL;
}

void cfrt_py_set_stats_json(int enable) {
    s_stats_json = enable ? 1 : 0;
}

static uint64_t cfrt_py_get_overflow_fallbacks(void) {
    return s_overflow_fallbacks;
}

/* Optional fastcall trampoline symbols (zero ctypes/libffi per call) */
static int s_fastcall_ok = 0;
static int s_unicode_ok = 0;
static FnPyCFunctionNewEx s_PyCFunction_NewEx = NULL;
static FnPyCapsuleNew s_PyCapsule_New = NULL;
static FnPyCapsuleGetPointer s_PyCapsule_GetPointer = NULL;
static FnPyLongAsLongLong s_PyLong_AsLongLong = NULL;
static FnPyLongFromLongLong s_PyLong_FromLongLong = NULL;
static FnPyFloatAsDouble s_PyFloat_AsDouble = NULL;
static FnPyFloatFromDouble s_PyFloat_FromDouble = NULL;
static FnPyUnicodeAsUTF8 s_PyUnicode_AsUTF8 = NULL;
static FnPyUnicodeFromString s_PyUnicode_FromString = NULL;
static FnPyTupleNew s_PyTuple_New = NULL;
static FnPyTupleSetItem s_PyTuple_SetItem = NULL;
static FnPyObjectCall s_PyObject_Call = NULL;
static FnPyIncRef s_Py_IncRef = NULL;
static FnPyDecRef s_Py_DecRef = NULL;
static FnPyErrClear s_PyErr_Clear = NULL;
static FnPyErrOccurred s_PyErr_Occurred = NULL;
static void *s_PyLong_Type = NULL;
static void *s_PyFloat_Type = NULL;
static void *s_PyUnicode_Type = NULL;

static const int64_t CF_PY_RAISE_SENTINEL = (-9223372036854775807LL);

typedef struct CfFastFn {
    void *addr;
    int arity;
    uint32_t fp_mask;
    int ret_fp;
    int has_raise_guard;
    CfPyObj *orig_fn;
    CfPyMethodDef def;
    char name[128];
} CfFastFn;

static void cf_fastfn_dtor(CfPyObj *cap) {
    CfFastFn *f = (CfFastFn *)s_PyCapsule_GetPointer(cap, "cfabric.fastfn");
    if (!f) return;
    if (f->orig_fn && s_Py_DecRef) s_Py_DecRef(f->orig_fn);
    free(f);
}

static CfPyObj *cf_fastcall_fallback(CfFastFn *f, CfPyObj *const *args, intptr_t nargs) {
    CfPyObj *tup = s_PyTuple_New(nargs);
    if (!tup) return NULL;
    for (intptr_t i = 0; i < nargs; i++) {
        s_Py_IncRef(args[i]);
        s_PyTuple_SetItem(tup, i, args[i]);
    }
    CfPyObj *res = s_PyObject_Call(f->orig_fn, tup, NULL);
    s_Py_DecRef(tup);
    return res;
}

static inline int cf_read_i64(CfPyObj *o, int64_t *out) {
    if (!o || o->ob_type != s_PyLong_Type) return 0;
    long long v = s_PyLong_AsLongLong(o);
    if (v == -1 && s_PyErr_Occurred && s_PyErr_Occurred()) {
        if (s_PyErr_Clear) s_PyErr_Clear();
        s_overflow_fallbacks++;
        return 0;
    }
    *out = (int64_t)v;
    return 1;
}

static int cf_read_f64(CfPyObj *o, double *out) {
    if (!o) return 0;
    if (o->ob_type == s_PyFloat_Type) {
        *out = s_PyFloat_AsDouble(o);
        return 1;
    }
    if (o->ob_type == s_PyLong_Type) {
        long long v = s_PyLong_AsLongLong(o);
        if (v == -1 && s_PyErr_Occurred && s_PyErr_Occurred()) {
            if (s_PyErr_Clear) s_PyErr_Clear();
            s_overflow_fallbacks++;
            return 0;
        }
        *out = (double)v;
        return 1;
    }
    return 0;
}

/* Borrowed UTF-8 pointer valid ONLY for the duration of the trampoline call frame. */
static inline const char *cf_read_cstr(CfPyObj *o) {
    if (!s_unicode_ok || !o || o->ob_type != s_PyUnicode_Type) return NULL;
    const char *s = s_PyUnicode_AsUTF8(o);
    if (!s) {
        if (s_PyErr_Occurred && s_PyErr_Occurred() && s_PyErr_Clear) s_PyErr_Clear();
        return NULL;
    }
    return s;
}

static CfPyObj *cf_str_fastcall_trampoline(CfPyObj *self, CfPyObj *const *args, intptr_t nargs) {
    CfFastFn *f = (CfFastFn *)s_PyCapsule_GetPointer(self, "cfabric.fastfn");
    if (!f || nargs != f->arity)
        return f ? cf_fastcall_fallback(f, args, nargs) : NULL;
    if (f->arity == 1) {
        const char *s0 = cf_read_cstr(args[0]);
        if (!s0) return cf_fastcall_fallback(f, args, nargs);
        if (f->ret_fp) {
            const char *res = ((const char *(*)(const char *))(uintptr_t)f->addr)(s0);
            return res ? s_PyUnicode_FromString(res) : cf_fastcall_fallback(f, args, nargs);
        }
        int64_t r = ((int64_t (*)(const char *))(uintptr_t)f->addr)(s0);
        if (f->has_raise_guard && r == CF_PY_RAISE_SENTINEL)
            return cf_fastcall_fallback(f, args, nargs);
        return s_PyLong_FromLongLong((long long)r);
    }
    return cf_fastcall_fallback(f, args, nargs);
}

static CfPyObj *cfrt_py_make_str_fastcall(int64_t addr, int arity, int ret_str,
                                          const char *name, CfPyObj *orig_fn) {
    if (!s_fastcall_ok || !s_unicode_ok || !addr || !orig_fn || arity != 1) return NULL;
    CfFastFn *f = (CfFastFn *)calloc(1, sizeof(*f));
    if (!f) return NULL;
    f->addr = (void *)(uintptr_t)addr;
    f->arity = arity;
    f->ret_fp = ret_str ? 1 : 0;
    snprintf(f->name, sizeof(f->name), "%s", name ? name : "cf_sfn");
    f->def.ml_name = f->name;
    f->def.ml_meth = (void *)(uintptr_t)cf_str_fastcall_trampoline;
    f->def.ml_flags = CF_PY_METH_FASTCALL;
    f->def.ml_doc = "CFabric native JIT string function";
    s_Py_IncRef(orig_fn);
    f->orig_fn = orig_fn;
    CfPyObj *cap = s_PyCapsule_New(f, "cfabric.fastfn", cf_fastfn_dtor);
    if (!cap) {
        s_Py_DecRef(orig_fn);
        free(f);
        return NULL;
    }
    CfPyObj *cfunc = s_PyCFunction_NewEx(&f->def, cap, NULL);
    s_Py_DecRef(cap);
    return cfunc;
}

static CfPyObj *cf_fastcall_trampoline(CfPyObj *self, CfPyObj *const *args, intptr_t nargs) {
    CfFastFn *f = (CfFastFn *)s_PyCapsule_GetPointer(self, "cfabric.fastfn");
    if (!f || nargs != f->arity) {
        return f ? cf_fastcall_fallback(f, args, nargs) : NULL;
    }
    int ar = f->arity;
    uint32_t fm = f->fp_mask;
    if (fm == 0) {
        int64_t a[6] = {0, 0, 0, 0, 0, 0};
        for (int i = 0; i < ar; i++) {
            if (!cf_read_i64(args[i], &a[i]))
                return cf_fastcall_fallback(f, args, nargs);
        }
        if (f->ret_fp) {
            double r = 0.0;
            if (ar == 0) r = ((double (*)(void))(uintptr_t)f->addr)();
            else if (ar == 1) r = ((double (*)(int64_t))(uintptr_t)f->addr)(a[0]);
            else if (ar == 2) r = ((double (*)(int64_t, int64_t))(uintptr_t)f->addr)(a[0], a[1]);
            else if (ar == 3) r = ((double (*)(int64_t, int64_t, int64_t))(uintptr_t)f->addr)(a[0], a[1], a[2]);
            else if (ar == 4) r = ((double (*)(int64_t, int64_t, int64_t, int64_t))(uintptr_t)f->addr)(a[0], a[1], a[2], a[3]);
            else if (ar == 5) r = ((double (*)(int64_t, int64_t, int64_t, int64_t, int64_t))(uintptr_t)f->addr)(a[0], a[1], a[2], a[3], a[4]);
            else if (ar == 6) r = ((double (*)(int64_t, int64_t, int64_t, int64_t, int64_t, int64_t))(uintptr_t)f->addr)(a[0], a[1], a[2], a[3], a[4], a[5]);
            else return cf_fastcall_fallback(f, args, nargs);
            return s_PyFloat_FromDouble(r);
        } else {
            int64_t r = 0;
            if (ar == 0) r = ((int64_t (*)(void))(uintptr_t)f->addr)();
            else if (ar == 1) r = ((int64_t (*)(int64_t))(uintptr_t)f->addr)(a[0]);
            else if (ar == 2) r = ((int64_t (*)(int64_t, int64_t))(uintptr_t)f->addr)(a[0], a[1]);
            else if (ar == 3) r = ((int64_t (*)(int64_t, int64_t, int64_t))(uintptr_t)f->addr)(a[0], a[1], a[2]);
            else if (ar == 4) r = ((int64_t (*)(int64_t, int64_t, int64_t, int64_t))(uintptr_t)f->addr)(a[0], a[1], a[2], a[3]);
            else if (ar == 5) r = ((int64_t (*)(int64_t, int64_t, int64_t, int64_t, int64_t))(uintptr_t)f->addr)(a[0], a[1], a[2], a[3], a[4]);
            else if (ar == 6) r = ((int64_t (*)(int64_t, int64_t, int64_t, int64_t, int64_t, int64_t))(uintptr_t)f->addr)(a[0], a[1], a[2], a[3], a[4], a[5]);
            else return cf_fastcall_fallback(f, args, nargs);
            if (f->has_raise_guard && r == CF_PY_RAISE_SENTINEL)
                return cf_fastcall_fallback(f, args, nargs);
            return s_PyLong_FromLongLong((long long)r);
        }
    } else if (ar > 0 && fm == ((1u << ar) - 1u)) {
        double d[6] = {0.0, 0.0, 0.0, 0.0, 0.0, 0.0};
        for (int i = 0; i < ar; i++) {
            if (!cf_read_f64(args[i], &d[i]))
                return cf_fastcall_fallback(f, args, nargs);
        }
        if (f->ret_fp) {
            double r = 0.0;
            if (ar == 1) r = ((double (*)(double))(uintptr_t)f->addr)(d[0]);
            else if (ar == 2) r = ((double (*)(double, double))(uintptr_t)f->addr)(d[0], d[1]);
            else if (ar == 3) r = ((double (*)(double, double, double))(uintptr_t)f->addr)(d[0], d[1], d[2]);
            else if (ar == 4) r = ((double (*)(double, double, double, double))(uintptr_t)f->addr)(d[0], d[1], d[2], d[3]);
            else if (ar == 5) r = ((double (*)(double, double, double, double, double))(uintptr_t)f->addr)(d[0], d[1], d[2], d[3], d[4]);
            else if (ar == 6) r = ((double (*)(double, double, double, double, double, double))(uintptr_t)f->addr)(d[0], d[1], d[2], d[3], d[4], d[5]);
            else return cf_fastcall_fallback(f, args, nargs);
            return s_PyFloat_FromDouble(r);
        } else {
            int64_t r = 0;
            if (ar == 1) r = ((int64_t (*)(double))(uintptr_t)f->addr)(d[0]);
            else if (ar == 2) r = ((int64_t (*)(double, double))(uintptr_t)f->addr)(d[0], d[1]);
            else if (ar == 3) r = ((int64_t (*)(double, double, double))(uintptr_t)f->addr)(d[0], d[1], d[2]);
            else if (ar == 4) r = ((int64_t (*)(double, double, double, double))(uintptr_t)f->addr)(d[0], d[1], d[2], d[3]);
            else if (ar == 5) r = ((int64_t (*)(double, double, double, double, double))(uintptr_t)f->addr)(d[0], d[1], d[2], d[3], d[4]);
            else if (ar == 6) r = ((int64_t (*)(double, double, double, double, double, double))(uintptr_t)f->addr)(d[0], d[1], d[2], d[3], d[4], d[5]);
            else return cf_fastcall_fallback(f, args, nargs);
            if (f->has_raise_guard && r == CF_PY_RAISE_SENTINEL)
                return cf_fastcall_fallback(f, args, nargs);
            return s_PyLong_FromLongLong((long long)r);
        }
    } else if (ar == 2) {
        if (fm == 1u) { /* (double, int64) */
            double d0 = 0.0;
            int64_t i1 = 0;
            if (!cf_read_f64(args[0], &d0) || !cf_read_i64(args[1], &i1))
                return cf_fastcall_fallback(f, args, nargs);
            if (f->ret_fp)
                return s_PyFloat_FromDouble(((double (*)(double, int64_t))(uintptr_t)f->addr)(d0, i1));
            int64_t r = ((int64_t (*)(double, int64_t))(uintptr_t)f->addr)(d0, i1);
            if (f->has_raise_guard && r == CF_PY_RAISE_SENTINEL)
                return cf_fastcall_fallback(f, args, nargs);
            return s_PyLong_FromLongLong((long long)r);
        } else if (fm == 2u) { /* (int64, double) */
            int64_t i0 = 0;
            double d1 = 0.0;
            if (!cf_read_i64(args[0], &i0) || !cf_read_f64(args[1], &d1))
                return cf_fastcall_fallback(f, args, nargs);
            if (f->ret_fp)
                return s_PyFloat_FromDouble(((double (*)(int64_t, double))(uintptr_t)f->addr)(i0, d1));
            int64_t r = ((int64_t (*)(int64_t, double))(uintptr_t)f->addr)(i0, d1);
            if (f->has_raise_guard && r == CF_PY_RAISE_SENTINEL)
                return cf_fastcall_fallback(f, args, nargs);
            return s_PyLong_FromLongLong((long long)r);
        }
    } else if (ar == 3 && fm == 4u) { /* (int64, int64, double) */
        int64_t i0 = 0, i1 = 0;
        double d2 = 0.0;
        if (!cf_read_i64(args[0], &i0) || !cf_read_i64(args[1], &i1) || !cf_read_f64(args[2], &d2))
            return cf_fastcall_fallback(f, args, nargs);
        if (f->ret_fp)
            return s_PyFloat_FromDouble(((double (*)(int64_t, int64_t, double))(uintptr_t)f->addr)(i0, i1, d2));
        int64_t r = ((int64_t (*)(int64_t, int64_t, double))(uintptr_t)f->addr)(i0, i1, d2);
        if (f->has_raise_guard && r == CF_PY_RAISE_SENTINEL)
            return cf_fastcall_fallback(f, args, nargs);
        return s_PyLong_FromLongLong((long long)r);
    } else if (ar == 3 && fm == 1u) { /* (double, int64, int64) */
        double d0 = 0.0;
        int64_t i1 = 0, i2 = 0;
        if (!cf_read_f64(args[0], &d0) || !cf_read_i64(args[1], &i1) || !cf_read_i64(args[2], &i2))
            return cf_fastcall_fallback(f, args, nargs);
        if (f->ret_fp)
            return s_PyFloat_FromDouble(((double (*)(double, int64_t, int64_t))(uintptr_t)f->addr)(d0, i1, i2));
        int64_t r = ((int64_t (*)(double, int64_t, int64_t))(uintptr_t)f->addr)(d0, i1, i2);
        if (f->has_raise_guard && r == CF_PY_RAISE_SENTINEL)
            return cf_fastcall_fallback(f, args, nargs);
        return s_PyLong_FromLongLong((long long)r);
    }
    return cf_fastcall_fallback(f, args, nargs);
}

static CfPyObj *cfrt_py_make_fastcall(int64_t addr, int arity, uint32_t fp_mask,
                                      int ret_fp, int has_raise_guard, const char *name, CfPyObj *orig_fn) {
    if (!s_fastcall_ok || !addr || !orig_fn) return NULL;
    if (arity < 0 || arity > 6) return NULL;
    int supported_mixed = (arity == 2 && (fp_mask == 1u || fp_mask == 2u)) ||
                          (arity == 3 && (fp_mask == 1u || fp_mask == 4u));
    if (fp_mask != 0 && fp_mask != ((1u << arity) - 1u) && !supported_mixed) return NULL;
    CfFastFn *f = (CfFastFn *)calloc(1, sizeof(*f));
    if (!f) return NULL;
    f->addr = (void *)(uintptr_t)addr;
    f->arity = arity;
    f->fp_mask = fp_mask;
    f->ret_fp = ret_fp;
    f->has_raise_guard = has_raise_guard;
    snprintf(f->name, sizeof(f->name), "%s", name ? name : "cf_fn");
    f->def.ml_name = f->name;
    f->def.ml_meth = (void *)(uintptr_t)cf_fastcall_trampoline;
    f->def.ml_flags = CF_PY_METH_FASTCALL;
    f->def.ml_doc = "CFabric native JIT function";
    s_Py_IncRef(orig_fn);
    f->orig_fn = orig_fn;
    CfPyObj *cap = s_PyCapsule_New(f, "cfabric.fastfn", cf_fastfn_dtor);
    if (!cap) {
        s_Py_DecRef(orig_fn);
        free(f);
        return NULL;
    }
    CfPyObj *cfn = s_PyCFunction_NewEx(&f->def, cap, NULL);
    s_Py_DecRef(cap);
    return cfn;
}

static void *try_open_libpython(const char *explicit_path) {
    if (explicit_path && explicit_path[0]) {
        void *h = dlopen(explicit_path, RTLD_LAZY | RTLD_GLOBAL);
        if (h) return h;
    }
    const char *cands[] = {
#if defined(__APPLE__)
        "/opt/homebrew/opt/python@3.15/Frameworks/Python.framework/Versions/3.15/Python",
        "/opt/homebrew/opt/python@3.14/Frameworks/Python.framework/Versions/3.14/Python",
        "/opt/homebrew/opt/python@3.13/Frameworks/Python.framework/Versions/3.13/Python",
        "/opt/homebrew/opt/python@3.12/Frameworks/Python.framework/Versions/3.12/Python",
        "/opt/homebrew/opt/python@3.11/Frameworks/Python.framework/Versions/3.11/Python",
        "/opt/homebrew/Frameworks/Python.framework/Python",
        "libpython3.15.dylib",
        "libpython3.14.dylib",
        "libpython3.13.dylib",
        "libpython3.12.dylib",
        "libpython3.11.dylib",
#else
        "libpython3.15.so.1.0",
        "libpython3.14.so.1.0",
        "libpython3.13.so.1.0",
        "libpython3.12.so.1.0",
        "libpython3.11.so.1.0",
        "libpython3.so",
#endif
        NULL
    };
    for (int i = 0; cands[i]; i++) {
        void *h = dlopen(cands[i], RTLD_LAZY | RTLD_GLOBAL);
        if (h) return h;
    }
    return NULL;
}

int cfrt_py_init(const char *libpython_path, const char *site_packages_dir) {
    if (s_py_lib) return 0;
    s_py_lib = try_open_libpython(libpython_path);
    if (!s_py_lib) {
        fprintf(stderr, "cfabric: pyhost: could not dlopen libpython (%s)\n", dlerror());
        return -1;
    }
    s_Py_InitializeEx = (FnPyInitializeEx)(uintptr_t)dlsym(s_py_lib, "Py_InitializeEx");
    s_PyRun_SimpleString = (FnPyRunSimpleString)(uintptr_t)dlsym(s_py_lib, "PyRun_SimpleString");
    s_Py_FinalizeEx = (FnPyFinalizeEx)(uintptr_t)dlsym(s_py_lib, "Py_FinalizeEx");
    if (!s_Py_InitializeEx || !s_PyRun_SimpleString || !s_Py_FinalizeEx) {
        fprintf(stderr, "cfabric: pyhost: missing stable ABI symbols in libpython\n");
        return -1;
    }
    s_Py_InitializeEx(0);

    /* Probe Stable-ABI fastcall symbols + verify ob_type header offset at runtime. */
    s_PyCFunction_NewEx = (FnPyCFunctionNewEx)(uintptr_t)dlsym(s_py_lib, "PyCFunction_NewEx");
    s_PyCapsule_New = (FnPyCapsuleNew)(uintptr_t)dlsym(s_py_lib, "PyCapsule_New");
    s_PyCapsule_GetPointer = (FnPyCapsuleGetPointer)(uintptr_t)dlsym(s_py_lib, "PyCapsule_GetPointer");
    s_PyLong_AsLongLong = (FnPyLongAsLongLong)(uintptr_t)dlsym(s_py_lib, "PyLong_AsLongLong");
    s_PyLong_FromLongLong = (FnPyLongFromLongLong)(uintptr_t)dlsym(s_py_lib, "PyLong_FromLongLong");
    s_PyFloat_AsDouble = (FnPyFloatAsDouble)(uintptr_t)dlsym(s_py_lib, "PyFloat_AsDouble");
    s_PyFloat_FromDouble = (FnPyFloatFromDouble)(uintptr_t)dlsym(s_py_lib, "PyFloat_FromDouble");
    s_PyUnicode_AsUTF8 = (FnPyUnicodeAsUTF8)(uintptr_t)dlsym(s_py_lib, "PyUnicode_AsUTF8");
    s_PyUnicode_FromString = (FnPyUnicodeFromString)(uintptr_t)dlsym(s_py_lib, "PyUnicode_FromString");
    s_PyTuple_New = (FnPyTupleNew)(uintptr_t)dlsym(s_py_lib, "PyTuple_New");
    s_PyTuple_SetItem = (FnPyTupleSetItem)(uintptr_t)dlsym(s_py_lib, "PyTuple_SetItem");
    s_PyObject_Call = (FnPyObjectCall)(uintptr_t)dlsym(s_py_lib, "PyObject_Call");
    s_Py_IncRef = (FnPyIncRef)(uintptr_t)dlsym(s_py_lib, "Py_IncRef");
    s_Py_DecRef = (FnPyDecRef)(uintptr_t)dlsym(s_py_lib, "Py_DecRef");
    s_PyErr_Clear = (FnPyErrClear)(uintptr_t)dlsym(s_py_lib, "PyErr_Clear");
    s_PyErr_Occurred = (FnPyErrOccurred)(uintptr_t)dlsym(s_py_lib, "PyErr_Occurred");
    s_PyLong_Type = dlsym(s_py_lib, "PyLong_Type");
    s_PyFloat_Type = dlsym(s_py_lib, "PyFloat_Type");
    s_PyUnicode_Type = dlsym(s_py_lib, "PyUnicode_Type");
    if (s_PyCFunction_NewEx && s_PyCapsule_New && s_PyCapsule_GetPointer &&
        s_PyLong_AsLongLong && s_PyLong_FromLongLong &&
        s_PyFloat_AsDouble && s_PyFloat_FromDouble &&
        s_PyTuple_New && s_PyTuple_SetItem && s_PyObject_Call &&
        s_Py_IncRef && s_Py_DecRef && s_PyErr_Clear && s_PyErr_Occurred &&
        s_PyLong_Type && s_PyFloat_Type) {
        CfPyObj *tl = s_PyLong_FromLongLong(42);
        CfPyObj *tf = s_PyFloat_FromDouble(1.5);
        if (tl && tf && tl->ob_type == s_PyLong_Type && tf->ob_type == s_PyFloat_Type) {
            s_fastcall_ok = 1;
        }
        if (tl) s_Py_DecRef(tl);
        if (tf) s_Py_DecRef(tf);
    }
    if (s_fastcall_ok && s_PyUnicode_AsUTF8 && s_PyUnicode_FromString && s_PyUnicode_Type) {
        CfPyObj *ts = s_PyUnicode_FromString("cf");
        if (ts && ts->ob_type == s_PyUnicode_Type) {
            const char *chk = s_PyUnicode_AsUTF8(ts);
            if (chk && chk[0] == 'c' && chk[1] == 'f' && chk[2] == '\0')
                s_unicode_ok = 1;
        }
        if (ts) s_Py_DecRef(ts);
    }

    if (site_packages_dir && site_packages_dir[0]) {
        char buf[2048];
        snprintf(buf, sizeof(buf),
                 "import sys, os\n"
                 "_sp = %s!r\n"
                 "if os.path.isdir(_sp) and _sp not in sys.path:\n"
                 "    sys.path.insert(0, _sp)\n",
                 "");
        /* Safely pass path via Python string literal */
        size_t slen = strlen(site_packages_dir);
        char *code = (char *)malloc(slen + 256);
        if (!code) return -1;
        snprintf(code, slen + 256,
                 "import sys, os\n"
                 "_cf_sp = \"");
        size_t off = strlen(code);
        for (size_t i = 0; i < slen; i++) {
            char c = site_packages_dir[i];
            if (c == '\\' || c == '"') code[off++] = '\\';
            code[off++] = c;
        }
        strcpy(code + off,
               "\"\n"
               "if os.path.isdir(_cf_sp) and _cf_sp not in sys.path:\n"
               "    sys.path.insert(0, _cf_sp)\n");
        (void)buf;
        int rc = s_PyRun_SimpleString(code);
        free(code);
        if (rc != 0) return -1;
    }
    return 0;
}

int cfrt_py_install_autojit(CfRtPyJitFn jit_fn, int threshold, int scan_all, int show_stats) {
    if (!s_PyRun_SimpleString) return -1;
    s_show_stats = show_stats;
    s_autojit_installed = 1;
    char script[32768];
    uintptr_t ptr = (uintptr_t)jit_fn;
    uintptr_t fc_ptr = s_fastcall_ok ? (uintptr_t)cfrt_py_make_fastcall : 0u;
    uintptr_t str_fc_ptr = (s_fastcall_ok && s_unicode_ok) ? (uintptr_t)cfrt_py_make_str_fastcall : 0u;
    uintptr_t ovf_ptr = (uintptr_t)cfrt_py_get_overflow_fallbacks;
    const char *allow_csv = s_allowlist ? s_allowlist : "";
    int sn = snprintf(script, sizeof(script),
        "import ast, builtins, ctypes, inspect, json, sys, time, types\n"
        "_cf_jit_cb = ctypes.CFUNCTYPE(ctypes.c_int64, ctypes.c_char_p, ctypes.c_char_p, ctypes.POINTER(ctypes.c_int), ctypes.POINTER(ctypes.c_uint32), ctypes.POINTER(ctypes.c_int))(%llu)\n"
        "_cf_fc_cb = ctypes.PYFUNCTYPE(ctypes.py_object, ctypes.c_int64, ctypes.c_int, ctypes.c_uint32, ctypes.c_int, ctypes.c_int, ctypes.c_char_p, ctypes.py_object)(%llu) if %d else None\n"
        "_cf_str_fc_cb = ctypes.PYFUNCTYPE(ctypes.py_object, ctypes.c_int64, ctypes.c_int, ctypes.c_int, ctypes.c_char_p, ctypes.py_object)(%llu) if %d else None\n"
        "_cf_ovf_cb = ctypes.CFUNCTYPE(ctypes.c_uint64)(%llu)\n"
        "_cf_threshold = %d\n"
        "_cf_scan_all = %s\n"
        "_cf_stats_json = %s\n"
        "_cf_allowlist = set(s.strip() for s in \"%s\".split(',') if s.strip())\n"
        "_cf_denylist = ('hashlib', 'hmac', 'secrets', 'ssl', 'cryptography', 'decimal')\n"
        "_cf_native_ids = set()\n"
        "_cf_orig_fns = {}\n"
        "_cf_stats = {'eligible': 0, 'compiled': 0, 'hot_promoted': 0, 'skipped': 0, 'fallback': 0, 'overflow_fallbacks': 0, 'compile_ms': 0.0, 'fns': [], 'fallback_fns': [], 'reasons': {}}\n"
        "def _cf_skip(reason):\n"
        "    _cf_stats['skipped'] += 1\n"
        "    r = _cf_stats['reasons']\n"
        "    r[reason] = r.get(reason, 0) + 1\n"
        "    return None\n"
        "_cf_allowed_nodes = (\n"
        "    ast.FunctionDef, ast.arguments, ast.arg, ast.Return, ast.Assign, ast.AugAssign,\n"
        "    ast.If, ast.While, ast.For, ast.Break, ast.Continue, ast.Pass, ast.Expr,\n"
        "    ast.BinOp, ast.UnaryOp, ast.BoolOp, ast.Compare, ast.IfExp, ast.Call,\n"
        "    ast.Name, ast.Constant, ast.Load, ast.Store, ast.Attribute,\n"
        "    ast.Add, ast.Sub, ast.Mult, ast.Div, ast.FloorDiv, ast.Mod, ast.Pow,\n"
        "    ast.BitAnd, ast.BitOr, ast.BitXor, ast.LShift, ast.RShift,\n"
        "    ast.UAdd, ast.USub, ast.Invert, ast.Not, ast.And, ast.Or,\n"
        "    ast.Eq, ast.NotEq, ast.Lt, ast.LtE, ast.Gt, ast.GtE,\n"
        "    ast.List, ast.Tuple, ast.Subscript, ast.Slice, ast.Dict, ast.Assert,\n"
        ")\n"
        "_cf_builtins_ok = {'abs', 'min', 'max', 'int', 'float', 'bool', 'range', 'len'}\n"
        "def _cf_is_eligible(fn, allow_trivial=False, _seen=None, _top=True):\n"
        "    if not isinstance(fn, types.FunctionType):\n"
        "        return _cf_skip('non_func')\n"
        "    if fn.__closure__:\n"
        "        return _cf_skip('closure')\n"
        "    if inspect.iscoroutinefunction(fn):\n"
        "        return _cf_skip('async_coro')\n"
        "    if inspect.isgeneratorfunction(fn):\n"
        "        return _cf_skip('generator')\n"
        "    # Fast in-memory __code__ pre-filter before inspect.getsource() + ast.parse()\n"
        "    co = getattr(fn, '__code__', None)\n"
        "    if co is not None:\n"
        "        if co.co_flags & (0x04 | 0x08 | 0x20 | 0x80 | 0x100 | 0x200):\n"
        "            return _cf_skip('varargs_or_kwargs' if (co.co_flags & 0x0C) else 'generator')\n"
        "        if co.co_kwonlyargcount or co.co_posonlyargcount:\n"
        "            return _cf_skip('varargs_or_kwargs')\n"
        "        if co.co_argcount > 6:\n"
        "            return _cf_skip('arity')\n"
        "    try:\n"
        "        import textwrap\n"
        "        src = textwrap.dedent(inspect.getsource(fn))\n"
        "        tree = ast.parse(src)\n"
        "    except Exception:\n"
        "        return _cf_skip('no_source')\n"
        "    if len(tree.body) != 1 or not isinstance(tree.body[0], ast.FunctionDef):\n"
        "        return _cf_skip('not_def')\n"
        "    fd = tree.body[0]\n"
        "    if fd.decorator_list:\n"
        "        return _cf_skip('decorator')\n"
        "    if fd.args.vararg or fd.args.kwarg or fd.args.kwonlyargs or fd.args.posonlyargs:\n"
        "        return _cf_skip('varargs_or_kwargs')\n"
        "    if not (0 <= len(fd.args.args) <= 6):\n"
        "        return _cf_skip('arity')\n"
        "    # Allow default arguments: bind & apply_defaults at Python wrapper boundary\n"
        "    has_defaults = bool(fd.args.defaults)\n"
        "    if has_defaults:\n"
        "        fd.args.defaults = []\n"
        "        src = ast.unparse(fd)\n"
        "    param_names = {a.arg for a in fd.args.args}\n"
        "    locals_ = set(param_names)\n"
        "    for node in ast.walk(fd):\n"
        "        if isinstance(node, ast.Name) and isinstance(node.ctx, ast.Store):\n"
        "            locals_.add(node.id)\n"
        "    # Collect pure same-module helper calls (up to 8 functions in call graph)\n"
        "    dep_names = set()\n"
        "    dep_fns = []\n"
        "    gdict = getattr(fn, '__globals__', None) or {}\n"
        "    for node in ast.walk(fd):\n"
        "        if isinstance(node, ast.Call) and isinstance(node.func, ast.Name):\n"
        "            cname = node.func.id\n"
        "            if cname != fd.name and cname not in _cf_builtins_ok and cname not in dep_names:\n"
        "                callee = gdict.get(cname)\n"
        "                callee = _cf_orig_fns.get(id(callee), callee)\n"
        "                if (isinstance(callee, types.FunctionType)\n"
        "                        and getattr(callee, '__module__', None) == getattr(fn, '__module__', None)\n"
        "                        and not callee.__closure__\n"
        "                        and not node.keywords):\n"
        "                    if _seen is None:\n"
        "                        _seen = set()\n"
        "                    if len(_seen) < 8 and cname not in _seen:\n"
        "                        dep_names.add(cname)\n"
        "                        dep_fns.append((cname, callee, len(node.args)))\n"
        "    allowed_names = locals_ | _cf_builtins_ok | dep_names | {'math', 'True', 'False', 'None', fd.name}\n"
        "    # Rewrite simple 'if <cond>: raise ...' guards into sentinel return -> Python fallback\n"
        "    has_raise_guard = False\n"
        "    new_body = []\n"
        "    for st in fd.body:\n"
        "        if (isinstance(st, ast.If) and not st.orelse and len(st.body) == 1 and isinstance(st.body[0], ast.Raise)):\n"
        "            has_raise_guard = True\n"
        "            new_body.append(ast.If(test=st.test, body=[ast.Return(value=ast.Constant(value=-9223372036854775807))], orelse=[]))\n"
        "        else:\n"
        "            new_body.append(st)\n"
        "    if has_raise_guard:\n"
        "        fd.body = new_body\n"
        "        ast.fix_missing_locations(fd)\n"
        "        src = ast.unparse(fd)\n"
        "    has_loop = any(isinstance(n, (ast.For, ast.While)) for n in ast.walk(fd))\n"
        "    has_self_rec = any(isinstance(n, ast.Call) and isinstance(n.func, ast.Name) and n.func.id == fd.name for n in ast.walk(fd))\n"
        "    doc_node = fd.body[0].value if (fd.body and isinstance(fd.body[0], ast.Expr) and isinstance(fd.body[0].value, ast.Constant) and isinstance(fd.body[0].value.value, str)) else None\n"
        "    for node in ast.walk(fd):\n"
        "        if not isinstance(node, _cf_allowed_nodes):\n"
        "            return _cf_skip(f'ast:{type(node).__name__}')\n"
        "        if node is not doc_node and isinstance(node, ast.Constant) and isinstance(node.value, (str, bytes)):\n"
        "            return _cf_skip('str_const')\n"
        "        if isinstance(node, ast.Name) and isinstance(node.ctx, ast.Load):\n"
        "            if node.id not in allowed_names:\n"
        "                return _cf_skip('global_ref')\n"
        "        if isinstance(node, ast.Attribute):\n"
        "            if not (isinstance(node.value, ast.Name) and node.value.id == 'math'):\n"
        "                return _cf_skip('attr_access')\n"
        "        if not (has_loop or has_self_rec or dep_names) and isinstance(node, ast.Return) and isinstance(node.value, ast.Name) and node.value.id in param_names:\n"
        "            return _cf_skip('passthrough')\n"
        "        if isinstance(node, ast.Return) and isinstance(node.value, (ast.Tuple, ast.List, ast.Dict)):\n"
        "            return _cf_skip('container_ret')\n"
        "        if isinstance(node, ast.Call):\n"
        "            if isinstance(node.func, ast.Name):\n"
        "                if node.func.id == fd.name:\n"
        "                    if len(node.args) != len(fd.args.args) or node.keywords:\n"
        "                        return _cf_skip('call_other')\n"
        "                elif node.func.id in dep_names:\n"
        "                    if node.keywords:\n"
        "                        return _cf_skip('call_kwargs')\n"
        "                elif node.func.id not in _cf_builtins_ok:\n"
        "                    return _cf_skip('call_other')\n"
        "            elif isinstance(node.func, ast.Attribute):\n"
        "                if not (isinstance(node.func.value, ast.Name) and node.func.value.id == 'math'):\n"
        "                    return _cf_skip('method_call')\n"
        "            else:\n"
        "                return _cf_skip('call_dyn')\n"
        "            if node.keywords:\n"
        "                return _cf_skip('call_kwargs')\n"
        "    if _seen is None:\n"
        "        _seen = set()\n"
        "    _seen.add(fd.name)\n"
        "    dep_srcs = []\n"
        "    for cname, callee, n_args in dep_fns:\n"
        "        if _cf_is_native(callee):\n"
        "            return _cf_skip('call_other')\n"
        "        csrc = _cf_is_eligible(callee, allow_trivial=True, _seen=_seen, _top=False)\n"
        "        if csrc is None:\n"
        "            return None\n"
        "        dep_srcs.append(csrc)\n"
        "    if _top and not allow_trivial and not (has_loop or has_self_rec or dep_srcs):\n"
        "        return _cf_skip('trivial_no_loop')\n"
        "    if dep_srcs:\n"
        "        return '\\n\\n'.join(dep_srcs + [src])\n"
        "    return src\n"
        "def _cf_jit_compile(fn, allow_trivial=False):\n"
        "    src = _cf_is_eligible(fn, allow_trivial=allow_trivial)\n"
        "    if src is None:\n"
        "        return None\n"
        "    _cf_stats['eligible'] += 1\n"
        "    if _cf_threshold <= 0:\n"
        "        return None\n"
        "    arity_out = ctypes.c_int(0)\n"
        "    fp_mask_out = ctypes.c_uint32(0)\n"
        "    ret_fp_out = ctypes.c_int(0)\n"
        "    t0 = time.perf_counter()\n"
        "    addr = _cf_jit_cb(src.encode('utf-8'), fn.__name__.encode('utf-8'), ctypes.byref(arity_out), ctypes.byref(fp_mask_out), ctypes.byref(ret_fp_out))\n"
        "    dt = (time.perf_counter() - t0) * 1000.0\n"
        "    _cf_stats['compile_ms'] += dt\n"
        "    if not addr:\n"
        "        _cf_stats['fallback'] += 1\n"
        "        _cf_stats['fallback_fns'].append(f\"{fn.__module__}.{fn.__name__}\")\n"
        "        return None\n"
        "    ar = arity_out.value\n"
        "    fp_mask = fp_mask_out.value\n"
        "    has_rg = 1 if ('-9223372036854775807' in src) else 0\n"
        "    if has_rg and ret_fp_out.value:\n"
        "        _cf_stats['fallback'] += 1\n"
        "        _cf_stats['fallback_fns'].append(f\"{fn.__module__}.{fn.__name__}\")\n"
        "        return None\n"
        "    ret_t = ctypes.c_double if ret_fp_out.value else ctypes.c_int64\n"
        "    arg_is_fp = [bool(fp_mask & (1 << i)) for i in range(ar)]\n"
        "    arg_ts = [ctypes.c_double if f else ctypes.c_int64 for f in arg_is_fp]\n"
        "    cfunc = ctypes.CFUNCTYPE(ret_t, *arg_ts)(addr)\n"
        "    has_fp = bool(fp_mask)\n"
        "    all_fp = (ar > 0 and fp_mask == ((1 << ar) - 1))\n"
        "    pysig = inspect.signature(fn)\n"
        "    has_defs = any(p.default is not inspect.Parameter.empty for p in pysig.parameters.values())\n"
        "    _cf_stats['compiled'] += 1\n"
        "    _cf_stats['fns'].append(f\"{fn.__module__}.{fn.__name__}\")\n"
        "    if _cf_fc_cb is not None and not has_defs and ar <= 6:\n"
        "        try:\n"
        "            cfn = _cf_fc_cb(addr, ar, fp_mask, ret_fp_out.value, has_rg, fn.__name__.encode('utf-8'), fn)\n"
        "            if cfn is not None:\n"
        "                _cf_native_ids.add(id(cfn))\n"
        "                _cf_orig_fns[id(cfn)] = fn\n"
        "                return cfn\n"
        "        except Exception:\n"
        "            pass\n"
        "    if not has_defs and not has_fp and ar == 1:\n"
        "        def _native_wrapper(a):\n"
        "            if type(a) is int:\n"
        "                return cfunc(a)\n"
        "            return fn(a)\n"
        "    elif not has_defs and not has_fp and ar == 2:\n"
        "        def _native_wrapper(a, b):\n"
        "            if type(a) is int and type(b) is int:\n"
        "                return cfunc(a, b)\n"
        "            return fn(a, b)\n"
        "    elif not has_defs and not has_fp and ar == 3:\n"
        "        def _native_wrapper(a, b, c):\n"
        "            if type(a) is int and type(b) is int and type(c) is int:\n"
        "                return cfunc(a, b, c)\n"
        "            return fn(a, b, c)\n"
        "    elif not has_defs and all_fp and ar == 1:\n"
        "        def _native_wrapper(a):\n"
        "            ta = type(a)\n"
        "            if ta is float or ta is int:\n"
        "                return cfunc(a)\n"
        "            return fn(a)\n"
        "    elif not has_defs and all_fp and ar == 2:\n"
        "        def _native_wrapper(a, b):\n"
        "            ta = type(a); tb = type(b)\n"
        "            if (ta is float or ta is int) and (tb is float or tb is int):\n"
        "                return cfunc(a, b)\n"
        "            return fn(a, b)\n"
        "    elif not has_defs and all_fp and ar == 3:\n"
        "        def _native_wrapper(a, b, c):\n"
        "            ta = type(a); tb = type(b); tc = type(c)\n"
        "            if (ta is float or ta is int) and (tb is float or tb is int) and (tc is float or tc is int):\n"
        "                return cfunc(a, b, c)\n"
        "            return fn(a, b, c)\n"
        "    else:\n"
        "        def _native_wrapper(*args, **kwargs):\n"
        "            if not kwargs and len(args) == ar:\n"
        "                if not has_fp:\n"
        "                    if all(type(a) is int for a in args):\n"
        "                        return cfunc(*args)\n"
        "                elif all_fp:\n"
        "                    if all(type(a) is float or type(a) is int for a in args):\n"
        "                        return cfunc(*args)\n"
        "            try:\n"
        "                ba = pysig.bind(*args, **kwargs)\n"
        "                ba.apply_defaults()\n"
        "                bargs = ba.args\n"
        "                if len(bargs) == ar:\n"
        "                    if not has_fp and all(type(a) is int for a in bargs):\n"
        "                        return cfunc(*bargs)\n"
        "                    if all_fp and all(type(a) is float or type(a) is int for a in bargs):\n"
        "                        return cfunc(*bargs)\n"
        "                    if has_fp and not all_fp and all((type(a) is float or type(a) is int) if arg_is_fp[i] else (type(a) is int) for i, a in enumerate(bargs)):\n"
        "                        return cfunc(*bargs)\n"
        "            except TypeError:\n"
        "                pass\n"
        "            return fn(*args, **kwargs)\n"
        "    _native_wrapper.__name__ = fn.__name__\n"
        "    _native_wrapper.__cfabric_native__ = True\n"
        "    _native_wrapper.__cfabric_addr__ = addr\n"
        "    _cf_native_ids.add(id(_native_wrapper))\n"
        "    _cf_orig_fns[id(_native_wrapper)] = fn\n"
        "    return _native_wrapper\n"
        "def _cf_is_native(obj):\n"
        "    return id(obj) in _cf_native_ids or (type(obj) is types.FunctionType and bool(getattr(obj, '__cfabric_native__', False)))\n"
        "def _cf_mod_allowed(mname, mfile, force=False):\n"
        "    top = (mname or '').split('.')[0]\n"
        "    if top in _cf_denylist:\n"
        "        return False\n"
        "    if _cf_allowlist:\n"
        "        return any(mname == p or (mname or '').startswith(p + '.') for p in _cf_allowlist)\n"
        "    if not force and not _cf_scan_all and ('site-packages' in (mfile or '') or '/lib/python' in (mfile or '') or 'Cellar/python' in (mfile or '')):\n"
        "        return False\n"
        "    return True\n"
        "def _cf_jit_module(mod, force=False, allow_trivial=False):\n"
        "    if not isinstance(mod, types.ModuleType):\n"
        "        return\n"
        "    mdict = mod.__dict__\n"
        "    mname = mdict.get('__name__', '') or ''\n"
        "    mfile = mdict.get('__file__', '') or ''\n"
        "    if not _cf_mod_allowed(mname, mfile, force=force):\n"
        "        return\n"
        "    for k, v in list(mdict.items()):\n"
        "        if k.startswith('_'):\n"
        "            continue\n"
        "        if type(v) is not types.FunctionType:\n"
        "            continue\n"
        "        if getattr(v, '__module__', None) != mname:\n"
        "            continue\n"
        "        if _cf_is_native(v):\n"
        "            continue\n"
        "        w = _cf_jit_compile(v, allow_trivial=allow_trivial)\n"
        "        if w is not None:\n"
        "            mdict[k] = w\n"
        "_cf_hot_counts = {}\n"
        "_cf_seen_codes = set()\n"
        "_cf_mon_tid = None\n"
        "def _cf_on_py_start(code, _offset):\n"
        "    if code in _cf_seen_codes:\n"
        "        return sys.monitoring.DISABLE\n"
        "    c = _cf_hot_counts.get(code, 0) + 1\n"
        "    if c < _cf_threshold:\n"
        "        _cf_hot_counts[code] = c\n"
        "        return None\n"
        "    _cf_seen_codes.add(code)\n"
        "    _cf_hot_counts.pop(code, None)\n"
        "    cfile = code.co_filename\n"
        "    for _m in list(sys.modules.values()):\n"
        "        if not isinstance(_m, types.ModuleType):\n"
        "            continue\n"
        "        _md = _m.__dict__\n"
        "        if (_md.get('__file__', '') or '') != cfile:\n"
        "            continue\n"
        "        if not _cf_mod_allowed(_md.get('__name__', '') or '', cfile, force=False):\n"
        "            break\n"
        "        for _k, _v in list(_md.items()):\n"
        "            if type(_v) is types.FunctionType and _v.__code__ is code and not _cf_is_native(_v):\n"
        "                _w = _cf_jit_compile(_v)\n"
        "                if _w is not None:\n"
        "                    _md[_k] = _w\n"
        "                    _cf_stats['hot_promoted'] += 1\n"
        "                break\n"
        "        break\n"
        "    return sys.monitoring.DISABLE\n"
        "def _cf_stop_monitoring():\n"
        "    global _cf_mon_tid\n"
        "    if _cf_mon_tid is not None and hasattr(sys, 'monitoring'):\n"
        "        try:\n"
        "            sys.monitoring.set_events(_cf_mon_tid, 0)\n"
        "            sys.monitoring.register_callback(_cf_mon_tid, sys.monitoring.events.PY_START, None)\n"
        "            sys.monitoring.free_tool_id(_cf_mon_tid)\n"
        "        except Exception:\n"
        "            pass\n"
        "        _cf_mon_tid = None\n"
        "if _cf_threshold > 0 and hasattr(sys, 'monitoring'):\n"
        "    for _tid in range(1, 6):\n"
        "        try:\n"
        "            if sys.monitoring.get_tool(_tid) is None:\n"
        "                sys.monitoring.use_tool_id(_tid, 'cfabric_jit')\n"
        "                sys.monitoring.register_callback(_tid, sys.monitoring.events.PY_START, _cf_on_py_start)\n"
        "                sys.monitoring.set_events(_tid, sys.monitoring.events.PY_START)\n"
        "                _cf_mon_tid = _tid\n"
        "                break\n"
        "        except Exception:\n"
        "            continue\n"
        "def _cf_print_stats():\n"
        "    s = _cf_stats\n"
        "    s['overflow_fallbacks'] = int(_cf_ovf_cb())\n"
        "    if _cf_stats_json:\n"
        "        print(json.dumps({'eligible': s['eligible'], 'compiled': s['compiled'], 'hot_promoted': s['hot_promoted'], 'skipped_dynamic': s['skipped'], 'fallback': s['fallback'], 'overflow_fallbacks': s['overflow_fallbacks'], 'compile_ms': round(s['compile_ms'], 3), 'fns': s['fns'], 'fallback_fns': s['fallback_fns'], 'reasons': s['reasons']}), file=sys.stderr)\n"
        "        return\n"
        "    extra = ''\n"
        "    if s['hot_promoted']:\n"
        "        extra += f\" hot_promoted={s['hot_promoted']}\"\n"
        "    if s['overflow_fallbacks']:\n"
        "        extra += f\" overflow_fallbacks={s['overflow_fallbacks']}\"\n"
        "    print(f\"[cfabric py-jit] eligible={s['eligible']} compiled={s['compiled']} skipped_dynamic={s['skipped']} fallback={s['fallback']}{extra} compile_total={s['compile_ms']:.3f}ms\", file=sys.stderr)\n"
        "    if s['fns']:\n"
        "        print(f\"[cfabric py-jit] native: {', '.join(s['fns'])}\", file=sys.stderr)\n"
        "    if s['fallback_fns']:\n"
        "        print(f\"[cfabric py-jit] fallback: {', '.join(s['fallback_fns'])}\", file=sys.stderr)\n"
        "    if s['reasons']:\n"
        "        top = sorted(s['reasons'].items(), key=lambda kv: -kv[1])[:12]\n"
        "        print('[cfabric py-jit] skip reasons: ' + ', '.join(f'{k}={v}' for k, v in top), file=sys.stderr)\n"
        "_cf_mod = types.ModuleType('_cfabric_native')\n"
        "_cf_mod.jit_module = _cf_jit_module\n"
        "_cf_mod.jit_compile = _cf_jit_compile\n"
        "_cf_mod.is_native = _cf_is_native\n"
        "_cf_mod.make_str_fastcall = _cf_str_fc_cb\n"
        "_cf_mod.stop_monitoring = _cf_stop_monitoring\n"
        "_cf_mod.stats = _cf_stats\n"
        "_cf_mod.print_stats = _cf_print_stats\n"
        "sys.modules['_cfabric_native'] = _cf_mod\n",
        (unsigned long long)ptr,
        (unsigned long long)fc_ptr,
        s_fastcall_ok ? 1 : 0,
        (unsigned long long)str_fc_ptr,
        (s_fastcall_ok && s_unicode_ok) ? 1 : 0,
        (unsigned long long)ovf_ptr,
        threshold,
        scan_all ? "True" : "False",
        s_stats_json ? "True" : "False",
        allow_csv);
    if (sn < 0 || (size_t)sn >= sizeof(script)) {
        fprintf(stderr, "cfabric: pyhost: autojit bootstrap script truncated (%d bytes)\n", sn);
        return -1;
    }
    return s_PyRun_SimpleString(script);
}

int cfrt_py_exec(const char *source) {
    if (!s_PyRun_SimpleString || !source) return -1;
    return s_PyRun_SimpleString(source);
}

int cfrt_py_exec_file(const char *path, int argc, const char **argv) {
    if (!s_PyRun_SimpleString || !path) return -1;
    size_t plen = strlen(path);
    size_t cap = plen + 2048;
    char *code = (char *)malloc(cap);
    if (!code) return -1;
    int off = snprintf(code, cap, "import sys, os, runpy\nsys.argv = [");
    code[off++] = '"';
    for (size_t i = 0; i < plen; i++) {
        if (path[i] == '\\' || path[i] == '"') code[off++] = '\\';
        code[off++] = path[i];
    }
    code[off++] = '"';
    for (int a = 0; a < argc; a++) {
        code[off++] = ',';
        code[off++] = '"';
        for (const char *p = argv[a]; *p && (size_t)off + 128 < cap; p++) {
            if (*p == '\\' || *p == '"') code[off++] = '\\';
            code[off++] = *p;
        }
        code[off++] = '"';
    }
    off += snprintf(code + off, cap - (size_t)off,
        "]\n"
        "_cf_dir = os.path.dirname(os.path.abspath(sys.argv[0]))\n"
        "if _cf_dir not in sys.path:\n"
        "    sys.path.insert(0, _cf_dir)\n"
        "_cf_ns = runpy.run_path(sys.argv[0], run_name='__cfabric_import__')\n"
        "if '_cfabric_native' in sys.modules:\n"
        "    import _cfabric_native as _cfn, types as _cft, sys as _cfs\n"
        "    _cf_main_mod = _cft.ModuleType('__cfabric_import__')\n"
        "    _cf_main_mod.__dict__.update(_cf_ns)\n"
        "    _cfn.jit_module(_cf_main_mod, force=True)\n"
        "    _cf_ns.update(_cf_main_mod.__dict__)\n"
        "    for _k, _v in list(_cf_ns.items()):\n"
        "        if type(_v) is _cft.FunctionType and isinstance(_v.__globals__, dict):\n"
        "            for _nk, _nv in _cf_main_mod.__dict__.items():\n"
        "                if _cfn.is_native(_nv):\n"
        "                    _v.__globals__[_nk] = _nv\n"
        "    for _m in list(_cfs.modules.values()):\n"
        "        _cfn.jit_module(_m)\n"
        "if 'cfabric_run' in _cf_ns:\n"
        "    _cf_ns['cfabric_run']()\n");
    int rc = s_PyRun_SimpleString(code);
    free(code);
    return rc;
}

void cfrt_py_finalize(void) {
    if (s_autojit_installed && s_PyRun_SimpleString) {
        s_PyRun_SimpleString("import _cfabric_native as _cfn; _cfn.stop_monitoring()");
        if (s_show_stats)
            s_PyRun_SimpleString("import _cfabric_native as _cfn; _cfn.print_stats()");
    }
    if (s_Py_FinalizeEx)
        (void)s_Py_FinalizeEx();
    s_autojit_installed = 0;
    s_py_lib = NULL;
    s_Py_InitializeEx = NULL;
    s_PyRun_SimpleString = NULL;
    s_Py_FinalizeEx = NULL;
}
