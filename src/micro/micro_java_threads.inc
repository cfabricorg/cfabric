/* State transitions and the list of started workers share a lock. A
 * completed worker releases that lock for the last time before a joiner
 * reaps it. Other joiners then see the terminal state. */
static void thread_prelude(void) {
    OUT("#include <pthread.h>\n#include <time.h>\n#include <errno.h>\n"
        "static pthread_key_t jkey;\n"
        "static pthread_mutex_t jlock = PTHREAD_MUTEX_INITIALIZER;\n"
        "static pthread_cond_t jdone = PTHREAD_COND_INITIALIZER;\n"
        "static JObject *jThread_currentThread(void) { return pthread_getspecific(jkey); }\n"
        "#define je (jThread_currentThread()->pending)\n");
}

static void thread_runtime(void) {
    int run = 0, field = 0;
    for (int i = 1; i <= j.nmember; i++) {
        JMember *m = &members[i];
        if (m->owner != j.thread) continue;
        if (named(m->name, "run")) run = i;
        if (named(m->name, "threadName")) field = i;
    }
    OUT("enum { JNEW, JRUNNING, JDONE, JOINED };\n"
        "static JObject *jworkers;\n"
        "static void jthreads_init(void) {\n"
        "    JObject *t = jalloc(sizeof(JObject)); t->tag = %d; t->jf%d = \"main\"; t->state = JRUNNING;\n"
        "    if (pthread_key_create(&jkey, 0) || pthread_setspecific(jkey, t)) abort();\n"
        "}\n"
        "static void *jworker(void *arg) {\n"
        "    JObject *t = arg; if (pthread_setspecific(jkey, t)) abort();\n"
        "    jv%d(t);\n"
        "    if (je) fprintf(stderr, \"Exception in thread %%s: %%s\\n\", t->jf%d, jtext(je->jf%d));\n"
        "    pthread_mutex_lock(&jlock); t->state = JDONE; pthread_cond_broadcast(&jdone);\n"
        "    pthread_mutex_unlock(&jlock); return 0;\n"
        "}\n", j.thread, field, run, field, j.message);
    OUT("static void jThread_start(JObject *t) {\n"
        "    pthread_mutex_lock(&jlock);\n"
        "    int started = t->state != JNEW;\n"
        "    int failed = !started && pthread_create(&t->tid, 0, jworker, t);\n"
        "    if (!started && !failed) { t->state = JRUNNING; t->nextThread = jworkers; jworkers = t; }\n"
        "    pthread_mutex_unlock(&jlock);\n"
        "    if (started) jfail(%d, \"thread already started\");\n"
        "    if (failed) jfail(%d, \"could not create thread\");\n"
        "}\n"
        "static bool jThread_isAlive(JObject *t) {\n"
        "    pthread_mutex_lock(&jlock); bool live = t->state == JRUNNING; pthread_mutex_unlock(&jlock); return live;\n"
        "}\n"
        "static void jThread_join(JObject *t) {\n"
        "    pthread_mutex_lock(&jlock);\n"
        "    while (t->state == JRUNNING) pthread_cond_wait(&jdone, &jlock);\n"
        "    if (t->state == JDONE) { pthread_join(t->tid, 0); t->state = JOINED; }\n"
        "    pthread_mutex_unlock(&jlock);\n"
        "}\n", exception_tag(EX_IllegalThreadStateException), exception_tag(EX_IllegalStateException));
    OUT("static const char *jThread_nextName(void) {\n"
        "    static int serial; char *s = jalloc(32);\n"
        "    pthread_mutex_lock(&jlock); int n = serial++; pthread_mutex_unlock(&jlock);\n"
        "    snprintf(s, 32, \"Thread-%%d\", n); return s;\n"
        "}\n"
        "static void jThread_sleep(long long ms) {\n"
        "    if (ms < 0) { jfail(%d, \"negative sleep duration\"); return; }\n"
        "    struct timespec ts = {ms / 1000, (ms %% 1000) * 1000000};\n"
        "    while (nanosleep(&ts, &ts) && errno == EINTR) {}\n"
        "}\n"
        "static void jthreads_finish(void) {\n"
        "    pthread_mutex_lock(&jlock); jThread_currentThread()->state = JOINED; pthread_cond_broadcast(&jdone);\n"
        "    while (jworkers) {\n"
        "        JObject *t = jworkers; jworkers = t->nextThread;\n"
        "        pthread_mutex_unlock(&jlock); jThread_join(t); pthread_mutex_lock(&jlock);\n"
        "    }\n"
        "    pthread_mutex_unlock(&jlock); pthread_key_delete(jkey);\n"
        "}\n", exception_tag(EX_IllegalArgumentException));
}
