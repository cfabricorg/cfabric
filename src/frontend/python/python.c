#include "py_internal.h"
#include "frontend/frontend.h"
#include "cfabric_ir.h"
#include "rt_core.h"

#include <string.h>

static const char *s_py_pkg_graph_path = NULL;
static int s_py_test_mode = 0;
static int s_py_jit_mode = 0;

void python_set_pkg_graph_path(const char *path) {
    s_py_pkg_graph_path = path;
}

void python_set_test_mode(int enabled) {
    s_py_test_mode = enabled ? 1 : 0;
}

void python_set_jit_mode(int enabled) {
    s_py_jit_mode = enabled ? 1 : 0;
}

void python_compile_pipeline(const char *source, const char *path) {
    int64_t start_ns = cf_now_ns();
    PyProgram prog;
    memset(&prog, 0, sizeof(prog));
    prog.test_mode = s_py_test_mode != 0;
    if (s_py_pkg_graph_path && s_py_pkg_graph_path[0])
        py_load_pkg_graph(&prog, s_py_pkg_graph_path);
    const char *root_name = prog.root_name ? prog.root_name : "__main__";
    py_parse_module(&prog, root_name, source, path, NULL, true);
    uint32_t groups = py_scan_core_groups(&prog);
    g_cf_py_core_groups = groups;
    if (s_py_jit_mode && groups != 0)
        cf_rt_core_prepare_groups(groups, "<python core runtime>");
    py_lower_program(&prog, path, start_ns);
    py_program_free(&prog);
}
