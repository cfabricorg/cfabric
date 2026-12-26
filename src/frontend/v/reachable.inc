#include "core_queue.h"

static void lower_reachable_bodies(VParser *p, uint32_t definitions) {
    CfCoreQueue queue;
    cf_core_queue_init(&queue);
    for (uint32_t id = 0; id < definitions; id++) {
        const VFunction *function = &functions[id];
        const IPCore *core = &g_cf.cores[id];
        bool initializer = module_initializer(function);
        if (p->program->files[function->file].module == 0 || !core->is_static ||
            function->markused || initializer || cf_function_gc_is_explicit_root(core->name))
            cf_queue_core(&queue, id);
    }
    for (size_t i = 0; i < constants.count; i++) {
        const VConstant *value = &constants.data[i];
        if (!runtime_constant(value)) continue;
        lower_constant_getter(p, value);
        cf_queue_references(&queue, &g_cf.cores[value->getter], false);
        save_native_batch(p, false);
    }
    if (p->startup_core >= 0) {
        for (size_t i = 0; i < globals.count; i++) {
            const VGlobal *global = &globals.data[i];
            if (global_initializer_body(global)) {
                lower_global_initializer(p, global);
                cf_queue_references(&queue, &g_cf.cores[global->initializer_id], false);
                save_native_batch(p, false);
            } else if (global->initializer.kind) {
                cf_queue_core(&queue, global->initializer_id);
            }
        }
    }
    size_t workers = 0, helpers = 0, adapters = 0;
    for (uint32_t i = 0;; i++) {
        while (i == queue.count) {
            if (helpers < record_helpers.count)
                lower_record_helper(p, record_helpers.data[helpers++]);
            else if (p->interface_equal_core >= 0 && !g_cf.cores[p->interface_equal_core].is_defined)
                lower_interface_equality(p);
            else if (p->string_alloc_core >= 0 && !g_cf.cores[p->string_alloc_core].is_defined)
                lower_string_helper(p, p->string_alloc_core);
            else if (p->literal_size_core >= 0 && !g_cf.cores[p->literal_size_core].is_defined)
                lower_string_helper(p, p->literal_size_core);
            else if (adapters < callbacks.count) {
                const VCallback *signature = &callbacks.data[adapters++];
                if (!signature->adapter) continue;
                lower_method_adapter(p, signature);
            } else return;
            cf_queue_references(&queue, p->core, false);
            save_native_batch(p, false);
        }
        uint16_t id = queue.ids[i];
        if (!functions[id].body.token.kind) continue;
        lower_function(p, id);
        cf_queue_references(&queue, &g_cf.cores[id], false);
        save_native_batch(p, false);
        while (workers < spawn_entries.count) {
            VSpawnEntry worker = spawn_entries.data[workers++];
            lower_spawn_entry(p, worker);
            cf_queue_references(&queue, &g_cf.cores[worker.thunk], false);
            save_native_batch(p, false);
        }
    }
}
