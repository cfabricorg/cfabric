#include "py_internal.h"
#include "frontend/frontend.h"
#include "cfabric_ir.h"

#include <string.h>

static const char *s_py_pkg_graph_path = NULL;
static int s_py_test_mode = 0;

void python_set_pkg_graph_path(const char *path) {
    s_py_pkg_graph_path = path;
}

void python_set_test_mode(int enabled) {
    s_py_test_mode = enabled ? 1 : 0;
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
    py_lower_program(&prog, path, start_ns);
    py_program_free(&prog);
}
