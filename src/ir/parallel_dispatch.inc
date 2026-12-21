/* The JIT compiles this directly. The native linker embeds the same C
 * source in the generated helper, so both modes use identical scheduling. */
CF_PAR_SOURCE(
static pthread_mutex_t s_par_lock = PTHREAD_MUTEX_INITIALIZER;

typedef struct {
    cf_par_fn fn;
    void *ctx;
    int chunks, next;
} ParJob;

static void *cf_par_worker(void *arg) {
    ParJob *job = arg;
    void *worked = NULL;
    for (;;) {
        int c = __atomic_fetch_add(&job->next, 1, __ATOMIC_RELAXED);
        if (c >= job->chunks) return worked;
        job->fn(c, job->chunks, job->ctx);
        worked = job;
    }
}

void cf_run_parallel(cf_par_fn fn, int nchunks, void *ctx, int64_t trips) {
    if (!fn || nchunks <= 0) return;
    int nt = cf_hw_threads();
    if (nt > 64) nt = 64;
    if (nt > nchunks) nt = nchunks;
    if (trips < 16LL * nt) nt = trips < 32 ? 1 : (int)(trips / 16);
    int spawned = 0, active = 1;
    if (nt <= 1 || pthread_mutex_trylock(&s_par_lock) != 0) {
        for (int c = 0; c < nchunks; c++) fn(c, nchunks, ctx);
    } else {
        ParJob job = {fn, ctx, nchunks, 0};
        pthread_t tids[64];
        for (int i = 1; i < nt; i++)
            if (!pthread_create(&tids[spawned], NULL, cf_par_worker, &job)) spawned++;
        active = cf_par_worker(&job) != NULL;
        for (int i = 0; i < spawned; i++) {
            void *worked = NULL;
            pthread_join(tids[i], &worked);
            active += worked != NULL;
        }
        pthread_mutex_unlock(&s_par_lock);
    }
    if (cf_par_trace)
        fprintf(stderr, "[dispatch] chunks=%d threads=%d active=%d mode=%s\n",
                nchunks, spawned+1, active, nchunks == 1 ? "single" :
                spawned ? "fork" : nt > 1 ? "busy" : "inline");
}
)
