/* CUDA adapter for the vector projection ABI. All driver calls are made
 * after the compiler workers have exited, including on a cache hit. */
#define TUNE_CUDA(call) do { \
    int rc_ = (call); \
    if (rc_) cf_die(0, "--gpu-tune: %s failed (CUDA error %d)", #call, rc_); \
} while (0)

static void tune_device(TuneRun *run) {
    CfCudaDriver *cu = &run->cu;
    unsigned char id[16];
    int major, minor, driver;
    int rc = cu->init(0);
    if (!rc) rc = cu->device(&run->device, run->options->device);
    if (rc) cf_die(0, "--gpu-tune cannot access device %u (CUDA error %d)", run->options->device, rc);
    TUNE_CUDA(cu->name(run->gpu, sizeof(run->gpu), run->device));
    TUNE_CUDA(cu->uuid(id, run->device));
    TUNE_CUDA(cu->capability(&major, &minor, run->device));
    TUNE_CUDA(cu->version(&driver));
    for (int i = 0; i < 16; i++) sprintf(run->profile.uuid + 2*i, "%02x", id[i]);
    run->profile.sm = major*10 + minor;
    run->profile.driver = driver;
    if (run->profile.mma && major < 8)
        cf_die(0, "packed BF16 tuning requires CUDA compute capability 8.0 or later");
}

/* The same small integers as project_cuda.reference_inputs. Exact values
 * in every format allow comparison across different reduction orders. */
static void tune_encode(void *buffer, size_t i, const char *format, int value) {
    float f = value;
    if (!strcmp(format, "FP32")) ((float *)buffer)[i] = f;
    else if (!strcmp(format, "BF16")) {
        uint32_t bits;
        memcpy(&bits, &f, sizeof(bits));
        ((uint16_t *)buffer)[i] = bits >> 16;
    } else {
        static const uint16_t half[] = {0, 0x3c00, 0x4000, 0x4200, 0x4400, 0x4500, 0x4600, 0x4700, 0x4800};
        ((uint16_t *)buffer)[i] = half[abs(value)] | (value < 0 ? 0x8000 : 0);
    }
}

static void tune_inputs(TuneRun *run, CfCudaPtr *x, CfCudaPtr *weights) {
    ChapelProfile *p = &run->profile;
    CfCudaDriver *cu = &run->cu;
    unsigned batch = p->batch ? p->batch : 1;
    size_t xb = (size_t)batch * p->cols * (!strcmp(p->features, "FP32") ? 4 : 2);
    size_t wb = (size_t)p->cols * (!strcmp(p->weights, "FP32") ? 4 : 2);
    size_t yb = (size_t)batch * p->rows * sizeof(float);
    TUNE_CUDA(cu->alloc(x, xb));
    unsigned stored = p->mma ? (p->rows + 15u) & ~15u : p->rows;
    TUNE_CUDA(cu->alloc(weights, stored * wb));
    TUNE_CUDA(cu->alloc(&run->output, yb));
    void *vector = malloc(xb), *matrix = calloc(stored, wb);
    run->result = malloc(yb);
    if (!vector || !matrix || !run->result) cf_die(0, "--gpu-tune cannot allocate reference buffers");
    /* Seven distinct inputs and a short period of weights repeat across
     * the shape. This checks every result with a bounded CPU reference. */
    for (unsigned b = 0; b < batch; b++)
        for (unsigned i = 0; i < p->cols; i++)
            tune_encode(vector, (size_t)b * p->cols + i, p->features, (int)((i+b) % 7) - 3);
    unsigned period = p->mma ? 17 : 16;
    for (unsigned r = 0; r < p->rows && r < period; r++) {
        for (unsigned i = 0; i < p->cols; i++) {
            size_t j = (size_t)r * p->cols + i;
            int w = (int)((j*13 + r*3) % 17) - 8;
            if (!p->mma) tune_encode(matrix, j, p->weights, w);
            for (unsigned b = 0; b < batch && b < 7; b++)
                run->expected[b][r] += ((int)((i+b) % 7) - 3) * w;
        }
    }
    if (p->mma) {
        /* Two consecutive 16x8 planes per tile. The 17-row period
         * detects using the previous tile even on a partial last row. */
        for (unsigned r = 0; r < p->rows; r++) {
            size_t tile = (size_t)(r & ~15u) * p->cols;
            unsigned row = r % period;
            for (unsigned i = 0; i < p->cols; i++) {
                size_t at = tile + (i/16)*256 + (i&8)*16 + (r&15)*8 + (i&7);
                size_t j = (size_t)row * p->cols + i;
                tune_encode(matrix, at, p->weights, (int)((j*13 + row*3) % 17) - 8);
            }
        }
    } else {
        for (unsigned r = 16; r < p->rows; r += 16) {
            size_t rows = p->rows - r < 16 ? p->rows - r : 16;
            memcpy((char *)matrix + r * wb, matrix, rows * wb);
        }
    }
    TUNE_CUDA(cu->upload(*x, vector, xb));
    TUNE_CUDA(cu->upload(*weights, matrix, stored * wb));
    free(vector);
    free(matrix);
    uint64_t slots[256] = {*x, *weights, run->output, p->rows, p->cols, p->batch};
    if (p->inline_args) {
        memcpy(run->slots, slots, sizeof(run->slots));
        return;
    }
    TUNE_CUDA(cu->alloc(&run->args, sizeof(slots)));
    TUNE_CUDA(cu->upload(run->args, slots, sizeof(slots)));
}

static void tune_batch(TuneRun *run, TuneKernel *k, unsigned blocks, unsigned threads) {
    uint64_t zero = 0;
    void *args[] = {run->profile.inline_args ? (void *)run->slots : (void *)&run->args, &zero};
    for (unsigned i = 0; i < run->options->repeats; i++)
        TUNE_CUDA(run->cu.launch(k->function, blocks, 1, 1, threads, 1, 1, 0, NULL, args, NULL));
    TUNE_CUDA(run->cu.sync(NULL));
}

static uint64_t tune_measure(void *context, size_t index) {
    TuneRun *run = context;
    TuneKernel *k = &run->kernels[index % run->count];
    unsigned rows = run->profile.rows, threads = run->profile.required[index % run->count];
    if (!threads) threads = ch_cuda_threads[index / run->count];
    unsigned blocks = profile_blocks(&run->profile, k->warp, threads);
    unsigned batch = run->profile.batch ? run->profile.batch : 1;
    size_t bytes = (size_t)batch * rows * sizeof(float);
    tune_batch(run, k, blocks, threads);
    memset(run->result, 0xff, bytes);
    TUNE_CUDA(run->cu.upload(run->output, run->result, bytes));
    TUNE_CUDA(run->cu.sync(NULL)); /* Finish the poison transfer before starting the timer. */
    int64_t start = cf_now_ns();
    tune_batch(run, k, blocks, threads);
    int64_t elapsed = cf_now_ns() - start;
    TUNE_CUDA(run->cu.download(run->result, run->output, bytes));
    for (unsigned b = 0; b < batch; b++) {
        for (unsigned r = 0; r < rows; r++) {
            float got = run->result[(size_t)b * rows + r], expected = run->expected[b % 7][r % (run->profile.mma ? 17 : 16)];
            if (got != expected)
                cf_die(0, "--gpu-tune verification failed for %s-%u at row %u batch %u (got %g, expected %g)",
                       k->name, threads, r, b, got, expected);
        }
    }
    return elapsed > 0 ? (uint64_t)elapsed : 0;
}

static void tune_benchmark(TuneRun *run) {
    CfCudaDriver *cu = &run->cu;
    void *context;
    TUNE_CUDA(cu->retain(&context, run->device));
    TUNE_CUDA(cu->push(context));
    CfCudaPtr x, weights;
    tune_inputs(run, &x, &weights);
    uint64_t *samples[CH_TUNE_VARIANTS * 3];
    int sizes = run->profile.required[0] ? 1 : 3;
    for (int i = 0; i < run->count; i++) {
        TuneKernel *k = &run->kernels[i];
        TUNE_CUDA(cu->load(&k->module, k->ptx));
        TUNE_CUDA(cu->function(&k->function, k->module, "cf_k_0"));
        for (int b = 0; b < sizes; b++) samples[b * run->count + i] = run->times[i][b];
    }
    if (!cf_tune_trials(run->count * sizes, samples, tune_measure, run)) cf_die(0, "invalid GPU timing");
    for (int i = 0; i < run->count; i++) TUNE_CUDA(cu->unload(run->kernels[i].module));
    if (!run->profile.inline_args) TUNE_CUDA(cu->free(run->args));
    TUNE_CUDA(cu->free(x));
    TUNE_CUDA(cu->free(weights));
    TUNE_CUDA(cu->free(run->output));
    TUNE_CUDA(cu->pop(&context));
    TUNE_CUDA(cu->release(run->device));
    free(run->result);
}
#undef TUNE_CUDA
