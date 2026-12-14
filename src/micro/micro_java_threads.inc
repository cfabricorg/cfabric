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
        "static void jThread_interrupt(JObject *t) {\n"
        "    pthread_mutex_lock(&jlock); t->interrupted = true; pthread_cond_broadcast(&jdone);\n"
        "    pthread_mutex_unlock(&jlock);\n"
        "}\n"
        "static bool jThread_isInterrupted(JObject *t) {\n"
        "    pthread_mutex_lock(&jlock); bool flag = t->interrupted; pthread_mutex_unlock(&jlock); return flag;\n"
        "}\n"
        "static bool jThread_interrupted(void) {\n"
        "    JObject *t = jThread_currentThread(); pthread_mutex_lock(&jlock);\n"
        "    bool flag = t->interrupted; t->interrupted = false; pthread_mutex_unlock(&jlock); return flag;\n"
        "}\n", exception_tag(EX_IllegalThreadStateException), exception_tag(EX_IllegalStateException));
    /* A null target means sleep. Shutdown joins have no interruptible caller.
     * Keep the same deadline when an unrelated worker signals the condition. */
    OUT("static void jwait(JObject *target, long long ms, JObject *caller) {\n"
        "    if (ms < 0) { jfail(%d, \"negative timeout\"); return; }\n"
        "    struct timespec end;\n"
        "    if (ms) {\n"
        "        clock_gettime(CLOCK_REALTIME, &end);\n"
        "        end.tv_sec += ms / 1000; end.tv_nsec += (ms %% 1000) * 1000000;\n"
        "        if (end.tv_nsec >= 1000000000) { end.tv_sec++; end.tv_nsec -= 1000000000; }\n"
        "    }\n"
        "    pthread_mutex_lock(&jlock);\n"
        "    int rc = 0;\n"
        "    while (!target || target->state == JRUNNING) {\n"
        "        if (caller && caller->interrupted) {\n"
        "            caller->interrupted = false; pthread_mutex_unlock(&jlock);\n"
        "            jfail(%d, \"interrupted\"); return;\n"
        "        }\n"
        "        if (rc || (!ms && !target)) break;\n"
        "        rc = ms ? pthread_cond_timedwait(&jdone, &jlock, &end) : pthread_cond_wait(&jdone, &jlock);\n"
        "    }\n"
        "    if (target && target->state == JDONE) { pthread_join(target->tid, 0); target->state = JOINED; }\n"
        "    pthread_mutex_unlock(&jlock);\n"
        "}\n"
        "static void jThread_join(JObject *t, long long ms) { jwait(t, ms, jThread_currentThread()); }\n"
        "static void jThread_sleep(long long ms) { jwait(0, ms, jThread_currentThread()); }\n",
        exception_tag(EX_IllegalArgumentException), exception_tag(EX_InterruptedException));
    OUT("static const char *jThread_nextName(void) {\n"
        "    static int serial; char *s = jalloc(32);\n"
        "    pthread_mutex_lock(&jlock); int n = serial++; pthread_mutex_unlock(&jlock);\n"
        "    snprintf(s, 32, \"Thread-%%d\", n); return s;\n"
        "}\n"
        "static void jthreads_finish(void) {\n"
        "    pthread_mutex_lock(&jlock); jThread_currentThread()->state = JOINED; pthread_cond_broadcast(&jdone);\n"
        "    while (jworkers) {\n"
        "        JObject *t = jworkers; jworkers = t->nextThread;\n"
        "        pthread_mutex_unlock(&jlock); jwait(t, 0, 0); pthread_mutex_lock(&jlock);\n"
        "    }\n"
        "    pthread_mutex_unlock(&jlock); pthread_key_delete(jkey);\n"
        "}\n");
}
