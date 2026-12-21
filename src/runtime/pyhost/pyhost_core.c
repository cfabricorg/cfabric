#define _POSIX_C_SOURCE 200809L

#include "pyhost_core.h"

#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Minimal Stable-ABI (abi3) CPython entry points loaded via dlopen().
 * Avoids any compile-time <Python.h> dependency and works across 3.9 - 3.15+. */
typedef void (*FnPyInitializeEx)(int);
typedef int (*FnPyRunSimpleString)(const char *);
typedef int (*FnPyFinalizeEx)(void);

static void *s_py_lib = NULL;
static FnPyInitializeEx s_Py_InitializeEx = NULL;
static FnPyRunSimpleString s_PyRun_SimpleString = NULL;
static FnPyFinalizeEx s_Py_FinalizeEx = NULL;
static int s_show_stats = 0;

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
    char script[16384];
    uintptr_t ptr = (uintptr_t)jit_fn;
    int sn = snprintf(script, sizeof(script),
        "import ast, builtins, ctypes, inspect, sys, time, types\n"
        "_cf_jit_cb = ctypes.CFUNCTYPE(ctypes.c_int64, ctypes.c_char_p, ctypes.c_char_p, ctypes.POINTER(ctypes.c_int), ctypes.POINTER(ctypes.c_uint32), ctypes.POINTER(ctypes.c_int))(%llu)\n"
        "_cf_threshold = %d\n"
        "_cf_scan_all = %s\n"
        "_cf_stats = {'eligible': 0, 'compiled': 0, 'skipped': 0, 'fallback': 0, 'compile_ms': 0.0, 'fns': [], 'fallback_fns': [], 'reasons': {}}\n"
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
        "def _cf_is_eligible(fn):\n"
        "    if not isinstance(fn, types.FunctionType):\n"
        "        return _cf_skip('non_func')\n"
        "    if fn.__closure__:\n"
        "        return _cf_skip('closure')\n"
        "    if inspect.iscoroutinefunction(fn):\n"
        "        return _cf_skip('async_coro')\n"
        "    if inspect.isgeneratorfunction(fn):\n"
        "        return _cf_skip('generator')\n"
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
        "    allowed_names = locals_ | _cf_builtins_ok | {'math', 'True', 'False', 'None'}\n"
        "    for node in ast.walk(fd):\n"
        "        if not isinstance(node, _cf_allowed_nodes):\n"
        "            return _cf_skip(f'ast:{type(node).__name__}')\n"
        "        if isinstance(node, ast.Name) and isinstance(node.ctx, ast.Load):\n"
        "            if node.id not in allowed_names:\n"
        "                return _cf_skip('global_ref')\n"
        "        if isinstance(node, ast.Attribute):\n"
        "            if not (isinstance(node.value, ast.Name) and node.value.id == 'math'):\n"
        "                return _cf_skip('attr_access')\n"
        "        if isinstance(node, ast.Return) and isinstance(node.value, ast.Name) and node.value.id in param_names:\n"
        "            return _cf_skip('passthrough')\n"
        "        if isinstance(node, ast.Return) and isinstance(node.value, (ast.Tuple, ast.List, ast.Dict)):\n"
        "            return _cf_skip('container_ret')\n"
        "        if isinstance(node, ast.Call):\n"
        "            if isinstance(node.func, ast.Name):\n"
        "                if node.func.id not in _cf_builtins_ok:\n"
        "                    return _cf_skip('call_other')\n"
        "            elif isinstance(node.func, ast.Attribute):\n"
        "                if not (isinstance(node.func.value, ast.Name) and node.func.value.id == 'math'):\n"
        "                    return _cf_skip('method_call')\n"
        "            else:\n"
        "                return _cf_skip('call_dyn')\n"
        "            if node.keywords:\n"
        "                return _cf_skip('call_kwargs')\n"
        "    return src\n"
        "def _cf_jit_compile(fn):\n"
        "    src = _cf_is_eligible(fn)\n"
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
        "    return _native_wrapper\n"
        "def _cf_jit_module(mod, force=False):\n"
        "    if mod is None or not hasattr(mod, '__dict__'):\n"
        "        return\n"
        "    mfile = getattr(mod, '__file__', '') or ''\n"
        "    if not force and not _cf_scan_all and ('site-packages' in mfile or '/lib/python' in mfile or 'Cellar/python' in mfile):\n"
        "        return\n"
        "    for k, v in list(mod.__dict__.items()):\n"
        "        if k.startswith('_') or not isinstance(v, types.FunctionType):\n"
        "            continue\n"
        "        if getattr(v, '__module__', None) != mod.__name__:\n"
        "            continue\n"
        "        if getattr(v, '__cfabric_native__', False):\n"
        "            continue\n"
        "        w = _cf_jit_compile(v)\n"
        "        if w is not None:\n"
        "            mod.__dict__[k] = w\n"
        "def _cf_print_stats():\n"
        "    s = _cf_stats\n"
        "    print(f\"[cfabric py-jit] eligible={s['eligible']} compiled={s['compiled']} skipped_dynamic={s['skipped']} fallback={s['fallback']} compile_total={s['compile_ms']:.3f}ms\", file=sys.stderr)\n"
        "    if s['fns']:\n"
        "        print(f\"[cfabric py-jit] native: {', '.join(s['fns'])}\", file=sys.stderr)\n"
        "    if s['fallback_fns']:\n"
        "        print(f\"[cfabric py-jit] fallback: {', '.join(s['fallback_fns'])}\", file=sys.stderr)\n"
        "    if s['reasons']:\n"
        "        top = sorted(s['reasons'].items(), key=lambda kv: -kv[1])[:12]\n"
        "        print('[cfabric py-jit] skip reasons: ' + ', '.join(f'{k}={v}' for k, v in top), file=sys.stderr)\n"
        "_cf_mod = types.ModuleType('_cfabric_native')\n"
        "_cf_mod.jit_module = _cf_jit_module\n"
        "_cf_mod.stats = _cf_stats\n"
        "_cf_mod.print_stats = _cf_print_stats\n"
        "sys.modules['_cfabric_native'] = _cf_mod\n",
        (unsigned long long)ptr,
        threshold,
        scan_all ? "True" : "False");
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
        "import _cfabric_native as _cfn, types as _cft, sys as _cfs\n"
        "_cf_main_mod = _cft.ModuleType('__cfabric_import__')\n"
        "_cf_main_mod.__dict__.update(_cf_ns)\n"
        "_cfn.jit_module(_cf_main_mod, force=True)\n"
        "_cf_ns.update(_cf_main_mod.__dict__)\n"
        "for _k, _v in list(_cf_ns.items()):\n"
        "    if hasattr(_v, '__globals__') and isinstance(_v.__globals__, dict):\n"
        "        for _nk, _nv in _cf_main_mod.__dict__.items():\n"
        "            if getattr(_nv, '__cfabric_native__', False):\n"
        "                _v.__globals__[_nk] = _nv\n"
        "for _m in list(_cfs.modules.values()):\n"
        "    _cfn.jit_module(_m)\n"
        "if 'cfabric_run' in _cf_ns:\n"
        "    _cf_ns['cfabric_run']()\n");
    int rc = s_PyRun_SimpleString(code);
    free(code);
    return rc;
}

void cfrt_py_finalize(void) {
    if (s_show_stats && s_PyRun_SimpleString)
        s_PyRun_SimpleString("import _cfabric_native as _cfn; _cfn.print_stats()");
    if (s_Py_FinalizeEx)
        (void)s_Py_FinalizeEx();
    s_py_lib = NULL;
    s_Py_InitializeEx = NULL;
    s_PyRun_SimpleString = NULL;
    s_Py_FinalizeEx = NULL;
}
