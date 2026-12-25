/* Native object batches already have disjoint IR. Keep optimizer and register
 * allocator scratch private to each worker. The parent joins the text in
 * source batch order and resolves branches between workers. */
#define MAX_OBJECT_WORKERS 8
#define DEFAULT_IR_WORKERS 4
#define MAX_OBJECT_BATCHES 32

typedef struct {
    uint32_t offset;
    uint32_t body;
} ArmCorePlacement;

typedef struct {
    uint32_t core_count;
    uint32_t label_base, label_count;
    uint32_t string_base, string_bytes;
    uint32_t code_bytes;
    uint32_t reloc_count;
    uint32_t call_count;
    ArmCorePlacement cores[MAX_CORES];
    uint32_t labels[MAX_LABELS]; /* only frontend label IDs are exported */
    ArmReloc relocs[MAX_NODES];
    ArmFixup calls[MAX_NODES];
    char strings[1024 * 1024];
    uint8_t code[JIT_BUF_SIZE];
} ArmObjectShard;

static void arm_object_worker(ArmObjectShard *shard, uint32_t first, uint32_t end,
                              bool source, bool parent_ir, bool trace) {
    if (!trace || (source && !parent_ir)) {
        int fd = open("/dev/null", O_WRONLY);
        if (fd >= 0) {
            dup2(fd, STDERR_FILENO);
            close(fd);
        }
    }

    /* Native object bytes are never executed in a worker. */
    g_cf.jit_buf = g_cf.jit_slab_base = shard->code;
    g_cf.jit_slab_size = sizeof(shard->code);
    for (uint32_t i = 0; i < g_cf.core_count; i++) g_cf.cores[i].jit_offset = UINT32_MAX;
    memset(s_lbl_off, 0xff, sizeof(s_lbl_off));

    cf_seek_object_batch(first);
    if (source && !parent_ir) {
        shard->label_base = g_cf.label_count;
        shard->string_base = g_cf.str_used;
        if (!cf_synth_object_body_span(first, end)) _exit(1);
        shard->string_bytes = g_cf.str_used - shard->string_base;
        if (shard->string_bytes > sizeof(shard->strings)) _exit(1);
        if (shard->string_bytes)
            memcpy(shard->strings, g_cf.str_pool + shard->string_base, shard->string_bytes);
    }

    uint32_t frontend_labels = g_cf.label_count;
    cf_arm64_emit_start();
    while (cf_load_object_batch()) {
        cf_opt_netlist();
        cf_pnr_allocate(ARCH_ARM64);
        cf_arm64_emit_batch();
        if (!source) break;
    }
    shard->label_count = frontend_labels;

    /* Labels introduced by optimization or by epilogues are worker-local.
     * Calls reference TU-wide core IDs and are resolved after concatenating. */
    uint32_t calls = 0;
    for (uint32_t i = 0; i < s_fix_cnt; i++) {
        const ArmFixup *fixup = &s_fixups[i];
        if (fixup->kind == AFIX_CORE_BL26 || fixup->kind == AFIX_CORE_TAIL26 ||
            fixup->kind == AFIX_CORE_B26) {
            if (calls == MAX_NODES) _exit(1);
            shard->calls[calls++] = *fixup;
        } else if (fixup->kind == AFIX_LBL_B26 || fixup->kind == AFIX_LBL_COND19 ||
                   fixup->kind == AFIX_LBL_TBZ14) {
            uint32_t offset = s_lbl_off[fixup->target_id];
            if (offset >= s_off) _exit(1);
            patch_arm_branch(fixup, offset);
        } else if (fixup->kind == AFIX_SWITCH_TBL) {
            if (!patch_switch_table(fixup)) _exit(1);
        } else {
            _exit(1);
        }
    }
    shard->core_count = g_cf.core_count;
    for (uint32_t i = 0; i < shard->core_count; i++) {
        const IPCore *core = &g_cf.cores[i];
        shard->cores[i] = (ArmCorePlacement){core->jit_offset, core->body_offset};
    }
    memcpy(shard->labels, s_lbl_off, frontend_labels * sizeof(*s_lbl_off));
    if (s_reloc_count > MAX_NODES) _exit(1);
    memcpy(shard->relocs, s_relocs, s_reloc_count * sizeof(*s_relocs));
    shard->reloc_count = s_reloc_count;
    shard->call_count = calls;
    shard->code_bytes = s_off;
    _exit(0);
}

static bool arm_join_shards(ArmObjectShard *const *shards, unsigned count, bool source) {
    uint32_t offsets[MAX_OBJECT_BATCHES];
    bool placed[MAX_CORES] = {0};
    uint32_t bytes = 0, relocs = 0;
    uint32_t labels = g_cf.label_count, strings = g_cf.str_used;
    for (unsigned w = 0; w < count; w++) {
        const ArmObjectShard *shard = shards[w];
        bytes = (bytes + 15u) & ~15u; /* preserve alignment inside each batch */
        offsets[w] = bytes;
        bytes += shard->code_bytes;
        relocs += shard->reloc_count;
        for (uint32_t i = 0; i < shard->core_count; i++)
            placed[i] |= shard->cores[i].offset != UINT32_MAX;
        if (source && shard->string_base != UINT32_MAX) {
            labels += shard->label_count - shard->label_base;
            if (labels > cf_label_limit() || shard->string_bytes > INT32_MAX - strings) return false;
            strings += shard->string_bytes;
        }
    }
    if (bytes > cf_jit_capacity() || (!g_cf.allow_buffer_growth && relocs > MAX_NODES)) return false;
    for (unsigned w = 0; w < count; w++) {
        const ArmObjectShard *shard = shards[w];
        for (uint32_t i = 0; i < shard->call_count; i++)
            if (!placed[shard->calls[i].target_id]) return false;
    }

    cf_fabric_write_enable();
    cf_arm64_emit_start();
    reserve_relocations(relocs);
    for (unsigned w = 0; w < count; w++) {
        const ArmObjectShard *shard = shards[w];
        uint32_t base = offsets[w];
        while (s_off < base) emit32(0xD503201Fu);
        memcpy(g_cf.jit_buf + base, shard->code, shard->code_bytes);
        s_off += shard->code_bytes;
        for (uint32_t i = 0; i < shard->core_count; i++) {
            ArmCorePlacement core = shard->cores[i];
            if (core.offset == UINT32_MAX) continue;
            g_cf.cores[i].jit_offset = base + core.offset;
            g_cf.cores[i].body_offset = base + core.body;
        }
        uint32_t first_label = 0, new_label = 0;
        uint32_t new_string = 0;
        bool remap = source && shard->string_base != UINT32_MAX;
        if (remap) {
            first_label = shard->label_base;
            new_label = g_cf.label_count;
            g_cf.label_count += shard->label_count - first_label;
            new_string = g_cf.str_used;
            if (shard->string_bytes) cf_store_literal(shard->strings, shard->string_bytes);
        }
        for (uint32_t i = first_label; i < shard->label_count; i++)
            if (shard->labels[i] != UINT32_MAX)
                s_lbl_off[new_label + i - first_label] = base + shard->labels[i];
        for (uint32_t i = 0; i < shard->reloc_count; i++) {
            ArmReloc reloc = shard->relocs[i];
            reloc.offset += base;
            if (remap && reloc.kind == RELOC_LABEL && reloc.target >= first_label)
                reloc.target = new_label + reloc.target - first_label;
            if (remap && reloc.kind == RELOC_STRING && reloc.target >= shard->string_base)
                reloc.target = new_string + reloc.target - shard->string_base;
            s_relocs[s_reloc_count++] = reloc;
        }
    }
    for (unsigned w = 0; w < count; w++) {
        const ArmObjectShard *shard = shards[w];
        for (uint32_t i = 0; i < shard->call_count; i++) {
            ArmFixup fixup = shard->calls[i];
            fixup.patch_off += offsets[w];
            const IPCore *target = &g_cf.cores[fixup.target_id];
            patch_arm_branch(&fixup, fixup.kind == AFIX_CORE_TAIL26 ? target->body_offset
                                                                   : target->jit_offset);
        }
    }
    g_cf.jit_len = s_off;
    cf_fabric_exec_enable();
    return true;
}

/* Only the native CLI enters this pipeline, with no other compiler threads.
 * All worker mappings are discarded on fallback. */
static struct {
    ArmObjectShard *shards[MAX_OBJECT_BATCHES];
    pid_t pids[MAX_OBJECT_BATCHES];
    pid_t owner;
    uint32_t first, nodes;
    unsigned submitted, reaped, jobs, source_jobs;
    bool trace, failed, source;
} s_object_pipeline;

static void arm_wait_object_batch(void) {
    bool ok = cf_wait_child(s_object_pipeline.pids[s_object_pipeline.reaped]);
    s_object_pipeline.reaped++;
    if (!ok) s_object_pipeline.failed = true;
}

static void arm_release_object_batches(void) {
    if (s_object_pipeline.owner != getpid()) return;
    while (s_object_pipeline.reaped < s_object_pipeline.submitted) arm_wait_object_batch();
    for (unsigned i = 0; i < s_object_pipeline.submitted; i++)
        munmap(s_object_pipeline.shards[i], sizeof(ArmObjectShard));
    memset(&s_object_pipeline, 0, sizeof(s_object_pipeline));
}

void cf_arm64_object_pipeline_begin(bool trace, bool try_source) {
    if (cf_safe_enabled() || CF_DEBUG || g_cf.lib_mode || (g_cf.cli_flags & CLI_DUMP_NETLIST) || cf_safe_getenv("CF_OPT_TRACE")) return;
    const char *jobs = cf_safe_getenv("CF_OBJECT_JOBS");
    if (!jobs && g_cf.tok_count < 150000) return;
    int workers = jobs ? atoi(jobs) : cf_hw_threads();
    if (workers < 2) return;
    if (workers > MAX_OBJECT_WORKERS) workers = MAX_OBJECT_WORKERS;

    static bool registered;
    if (!registered) {
        if (atexit(arm_release_object_batches) != 0) return;
        registered = true;
    }
    s_object_pipeline.owner = getpid();
    s_object_pipeline.jobs = !jobs && workers > DEFAULT_IR_WORKERS ?
        DEFAULT_IR_WORKERS : (unsigned)workers;
    s_object_pipeline.trace = trace;
    if (try_source)
        s_object_pipeline.source_jobs = (unsigned)workers;
}

bool cf_arm64_object_pipeline_active(void) {
    return s_object_pipeline.jobs != 0;
}

unsigned cf_arm64_object_source_jobs(void) {
    return s_object_pipeline.source_jobs;
}

bool cf_arm64_object_source_active(void) {
    return s_object_pipeline.source;
}

void cf_arm64_object_source_begin(void) {
    s_object_pipeline.source = true;
    s_object_pipeline.jobs = s_object_pipeline.source_jobs;
}

void cf_arm64_object_source_cancel(void) {
    s_object_pipeline.failed = true;
}

static void arm_launch_object_batch(uint32_t first, uint32_t end, bool parent_ir) {
    if (s_object_pipeline.failed) return;
    unsigned index = s_object_pipeline.submitted;
    if (index - s_object_pipeline.reaped == s_object_pipeline.jobs) arm_wait_object_batch();
    if (index == MAX_OBJECT_BATCHES || s_object_pipeline.failed) {
        s_object_pipeline.failed = true;
        return;
    }
    ArmObjectShard *shard = mmap(NULL, sizeof(*shard), PROT_READ | PROT_WRITE,
                                  MAP_SHARED | MAP_ANON, -1, 0);
    if (shard == MAP_FAILED) {
        s_object_pipeline.failed = true;
        return;
    }
    shard->string_base = UINT32_MAX;
    pid_t pid = fork();
    if (pid == 0)
        arm_object_worker(shard, first, end, s_object_pipeline.source, parent_ir, s_object_pipeline.trace);
    if (pid < 0) {
        munmap(shard, sizeof(*shard));
        s_object_pipeline.failed = true;
        return;
    }
    s_object_pipeline.shards[index] = shard;
    s_object_pipeline.pids[index] = pid;
    s_object_pipeline.submitted++;
}

void cf_arm64_object_source_span(uint32_t first, uint32_t end, bool parent_ir) {
    arm_launch_object_batch(first, end, parent_ir);
}

void cf_arm64_object_pipeline_body(uint32_t index, uint32_t nodes) {
    if (!s_object_pipeline.jobs || s_object_pipeline.failed || s_object_pipeline.source) return;
    if (!s_object_pipeline.nodes) s_object_pipeline.first = index;
    if (s_object_pipeline.nodes + nodes > MAX_NODES) {
        arm_launch_object_batch(s_object_pipeline.first, 0, false);
        s_object_pipeline.first = index;
        s_object_pipeline.nodes = 0;
    }
    s_object_pipeline.nodes += nodes;
}

bool cf_arm64_object_pipeline_finish(void) {
    if (!s_object_pipeline.jobs) return false;
    bool ok = false;
    if (s_object_pipeline.submitted && !s_object_pipeline.failed) {
        if (!s_object_pipeline.source) arm_launch_object_batch(s_object_pipeline.first, 0, false);
        while (s_object_pipeline.reaped < s_object_pipeline.submitted) arm_wait_object_batch();
        if (!s_object_pipeline.failed)
            ok = arm_join_shards(s_object_pipeline.shards, s_object_pipeline.submitted,
                                 s_object_pipeline.source);
    }
    if (s_object_pipeline.trace && s_object_pipeline.submitted)
        fprintf(stderr, "[object] %s %u batches (up to %u concurrent%s)\n",
                ok ? "pipelined" : "serial fallback after", s_object_pipeline.submitted,
                s_object_pipeline.jobs, s_object_pipeline.source ? ", including body parsing" : "");
    arm_release_object_batches();
    return ok;
}
