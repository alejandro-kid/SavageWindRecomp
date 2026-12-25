// The thread dump's host stacks (runtime/sampler.c sampler_thread_where) over threads that come and go: a new thread can
// get an ended one's handle value, and its stack must not be looked up by that (#1841: the game crashed in the dump).
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE  // (pthread_sigqueue, SIGRTMIN)
#endif
#include <stdio.h>

#ifdef _WIN32
#include "../runtime/sampler.c"

bool dispatch_host_fn(uintptr_t pc, uint64_t *guest, uintptr_t *off) { return (void)pc, (void)guest, (void)off, false; }
int kernel_running_threads(pthread_t *host, uint32_t *handle, uint64_t *entry, int max) { return (void)host, (void)handle, (void)entry, (void)max, 0; }
uint64_t renderer_present_count(void) { return 0; }
uint64_t plat_now_ns(void) { return 0; }
void plat_sleep_until_ns(uint64_t t) { (void)t; }
uint64_t rt_log_bytes;
void rt_log_capped(void) {}

static atomic_int stop;
static void *wait_main(void *arg) {
    while (atomic_load(&stop) != (int)(intptr_t)arg) Sleep(1);
    return NULL;
}

int main(void) {
    HANDLE seen[4096];
    int nseen = 0, again = 0;
    char where[512];
    for (int i = 1; i <= 400; i++) {
        pthread_t a;
        if (pthread_create(&a, NULL, wait_main, (void *)(intptr_t)i)) return printf("no thread\n"), 1;
        HANDLE h = (HANDLE)pthread_gethandle(a);
        for (int k = 0; k < nseen; k++) if (seen[k] == h) { again++; break; }
        seen[nseen++] = h;
        Sleep(1);
        if (sampler_thread_where(a, where, sizeof where) < 2) return printf("thread %d: no stack (%s)\n", i, where), 1;
        atomic_store(&stop, i);
        pthread_join(a, NULL);
    }
    if (!again) return printf("no handle value came again: nothing tested\n"), 1;
    printf("test_thread_where: OK (%d of 400 threads had an ended one's handle value)\n", again);
    return 0;
}
#elif defined(__linux__)
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#include "../runtime/sampler.c"

bool dispatch_host_fn(uintptr_t pc, uint64_t *guest, uintptr_t *off) {
    (void)pc;
    *guest = 0;
    *off = 0;
    return false;
}
uint64_t rt_log_bytes;
void rt_log_capped(void) {}

static int failures;
#define CHECK(cond, ...) do { \
    if (!(cond)) { fprintf(stderr, "test_thread_where: " __VA_ARGS__); fprintf(stderr, "\n"); failures++; } \
} while (0)

// Captures LOG output (rt.h's LOG writes to stderr) into a file for the sampler_other_threads checks.
static FILE *log_file;
static int saved_stderr = -1;
static void capture_begin(void) {
    fflush(stderr);
    saved_stderr = dup(STDERR_FILENO);
    log_file = tmpfile();
    if (saved_stderr >= 0 && log_file) dup2(fileno(log_file), STDERR_FILENO);
}
static size_t capture_end(char *buf, size_t n) {
    fflush(stderr);
    if (saved_stderr >= 0) {
        dup2(saved_stderr, STDERR_FILENO);
        close(saved_stderr);
        saved_stderr = -1;
    }
    size_t got = 0;
    if (log_file) {
        rewind(log_file);
        got = fread(buf, 1, n - 1, log_file);
        fclose(log_file);
        log_file = NULL;
    }
    buf[got] = 0;
    return got;
}

static pthread_mutex_t cond_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cond_cv = PTHREAD_COND_INITIALIZER;
static atomic_int cond_ready, cond_stop;

static void *cond_main(void *arg) {
    (void)arg;
    pthread_mutex_lock(&cond_lock);
    atomic_store(&cond_ready, 1);
    while (!atomic_load(&cond_stop)) pthread_cond_wait(&cond_cv, &cond_lock);
    pthread_mutex_unlock(&cond_lock);
    return NULL;
}

static void test_cond_thread(void) {
    atomic_store(&cond_ready, 0);
    atomic_store(&cond_stop, 0);
    pthread_t th;
    if (pthread_create(&th, NULL, cond_main, NULL)) {
        CHECK(0, "cond: pthread_create failed");
        return;
    }
    pthread_mutex_lock(&cond_lock);
    while (!atomic_load(&cond_ready)) {
        pthread_mutex_unlock(&cond_lock);
        sched_yield();
        pthread_mutex_lock(&cond_lock);
    }
    pthread_mutex_unlock(&cond_lock);
    char where[1024];
    int d = sampler_thread_where(th, where, sizeof where);
    CHECK(d >= 2, "cond thread: %d frames (%s)", d, where);
    CHECK(strncmp(where, "libc", 4) == 0, "cond thread: first frame is not libc: %s", where);
    CHECK(strstr(where, " < ") != NULL, "cond thread: no caller frame: %s", where);
    char log[8192];
    capture_begin();
    sampler_other_threads();
    capture_end(log, sizeof log);
    CHECK(strstr(log, "[threads] other ") != NULL, "sampler_other_threads: no per-thread line: %s", log);
    CHECK(strstr(log, "[threads] others: ") != NULL, "sampler_other_threads: no summary line: %s", log);
    CHECK(strstr(log, ": no answer") == NULL, "sampler_other_threads: unexpected no answer: %s", log);
    pthread_mutex_lock(&cond_lock);
    atomic_store(&cond_stop, 1);
    pthread_cond_broadcast(&cond_cv);
    pthread_mutex_unlock(&cond_lock);
    pthread_join(th, NULL);
}

struct spin_arg {
    atomic_int tid, started, release;
};

static void *spin_main(void *arg) {
    struct spin_arg *a = arg;
    atomic_store(&a->tid, (int)syscall(SYS_gettid));
    atomic_store(&a->started, 1);
    while (!atomic_load(&a->release)) sched_yield();
    return NULL;
}

static void test_many_threads(void) {
    static struct spin_arg spin;
    for (int i = 0; i < 200; i++) {
        atomic_store(&spin.tid, 0);
        atomic_store(&spin.started, 0);
        atomic_store(&spin.release, 0);
        pthread_t th;
        if (pthread_create(&th, NULL, spin_main, &spin)) {
            CHECK(0, "many: pthread_create %d failed", i);
            return;
        }
        while (!atomic_load(&spin.started)) sched_yield();
        char where[1024];
        int d = sampler_thread_where(th, where, sizeof where);
        CHECK(d > 0, "many: thread %d gave %d frames (%s)", i, d, where);
        atomic_store(&spin.release, 1);
        pthread_join(th, NULL);
    }
}

struct blocked_arg {
    atomic_int tid, ready, release;
};

static void *blocked_main(void *arg) {
    struct blocked_arg *a = arg;
    sigset_t all;
    sigfillset(&all);
    pthread_sigmask(SIG_BLOCK, &all, NULL);
    atomic_store(&a->tid, (int)syscall(SYS_gettid));
    atomic_store(&a->ready, 1);
    while (!atomic_load(&a->release)) sched_yield();
    return NULL;
}

static void test_blocked_signals(void) {
    static struct blocked_arg blocked;
    static struct spin_arg spin;
    atomic_store(&blocked.tid, 0);
    atomic_store(&blocked.ready, 0);
    atomic_store(&blocked.release, 0);
    pthread_t th;
    if (pthread_create(&th, NULL, blocked_main, &blocked)) {
        CHECK(0, "blocked: pthread_create failed");
        return;
    }
    while (!atomic_load(&blocked.ready)) sched_yield();
    char where[1024];
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    int d = sampler_thread_where(th, where, sizeof where);
    clock_gettime(CLOCK_MONOTONIC, &t1);
    long long ms = (long long)(t1.tv_sec - t0.tv_sec) * 1000LL +
                   (long long)(t1.tv_nsec - t0.tv_nsec) / 1000000;
    CHECK(d == 0, "blocked thread answered with %d frames (%s)", d, where);
    CHECK(where[0] == '\0', "blocked thread left output: %s", where);
    CHECK(ms < 1000, "blocked thread took %lld ms", ms);
    atomic_store(&blocked.release, 1);
    pthread_join(th, NULL);

    atomic_store(&spin.tid, 0);
    atomic_store(&spin.started, 0);
    atomic_store(&spin.release, 0);
    if (pthread_create(&th, NULL, spin_main, &spin)) {
        CHECK(0, "after blocked: pthread_create failed");
        return;
    }
    while (!atomic_load(&spin.started)) sched_yield();
    d = sampler_thread_where(th, where, sizeof where);
    CHECK(d > 0, "thread after blocked one gave %d frames (%s)", d, where);
    atomic_store(&spin.release, 1);
    pthread_join(th, NULL);
}

static bool line_for_tid(const char *log, int tid, char *line, size_t n) {
    char pat[48];
    snprintf(pat, sizeof pat, "[threads] other %d ", tid);
    const char *p = strstr(log, pat);
    if (!p) return false;
    size_t len = strcspn(p, "\n");
    if (len >= n) len = n - 1;
    memcpy(line, p, len);
    line[len] = 0;
    return true;
}

static void test_other_threads(void) {
    static struct spin_arg not_asked, answered;
    static struct blocked_arg blocked;
    atomic_store(&not_asked.tid, 0);
    atomic_store(&not_asked.started, 0);
    atomic_store(&not_asked.release, 0);
    atomic_store(&answered.tid, 0);
    atomic_store(&answered.started, 0);
    atomic_store(&answered.release, 0);
    atomic_store(&blocked.tid, 0);
    atomic_store(&blocked.ready, 0);
    atomic_store(&blocked.release, 0);
    pthread_t t_not, t_ans, t_blk;
    if (pthread_create(&t_not, NULL, spin_main, &not_asked) ||
        pthread_create(&t_ans, NULL, spin_main, &answered) ||
        pthread_create(&t_blk, NULL, blocked_main, &blocked)) {
        CHECK(0, "other: pthread_create failed");
        return;
    }
    while (!atomic_load(&not_asked.started) || !atomic_load(&answered.started) ||
           !atomic_load(&blocked.ready)) sched_yield();
    int tid_not = atomic_load(&not_asked.tid);
    int tid_ans = atomic_load(&answered.tid);
    int tid_blk = atomic_load(&blocked.tid);
    char where[1024];
    int d = sampler_thread_where(t_ans, where, sizeof where);
    CHECK(d > 0, "other: answered thread gave %d frames (%s)", d, where);
    char log[8192], line[1024], pat[48];
    capture_begin();
    sampler_other_threads();
    capture_end(log, sizeof log);
    bool got = line_for_tid(log, tid_not, line, sizeof line);
    const char *colon = got ? strstr(line, ": ") : NULL;
    CHECK(got && colon && colon[2] && strcmp(colon + 2, "no answer") != 0 &&
          strstr(colon + 2, " < ") != NULL, "other: untouched thread without frames: %s", log);
    CHECK(line_for_tid(log, tid_blk, line, sizeof line) &&
          strstr(line, ": no answer") != NULL, "other: blocked thread not unanswered: %s", log);
    snprintf(pat, sizeof pat, "[threads] other %d ", tid_ans);
    CHECK(strstr(log, pat) == NULL, "other: answered thread was listed: %s", log);
    CHECK(strstr(log, "[threads] others: ") != NULL &&
          strstr(log, " 1 without an answer, ") != NULL, "other: no summary line: %s", log);
    capture_begin();
    sampler_other_threads();
    capture_end(log, sizeof log);
    got = line_for_tid(log, tid_ans, line, sizeof line);
    colon = got ? strstr(line, ": ") : NULL;
    CHECK(got && colon && colon[2] && strcmp(colon + 2, "no answer") != 0 &&
          strstr(colon + 2, " < ") != NULL, "other: second call did not list the omitted thread: %s", log);
    atomic_store(&not_asked.release, 1);
    atomic_store(&answered.release, 1);
    atomic_store(&blocked.release, 1);
    pthread_join(t_not, NULL);
    pthread_join(t_ans, NULL);
    pthread_join(t_blk, NULL);
}

int main(void) {
    test_cond_thread();
    test_other_threads();
    test_many_threads();
    test_blocked_signals();
    if (failures) {
        printf("test_thread_where: failed (%d checks)\n", failures);
        return 1;
    }
    printf("test_thread_where: OK\n");
    return 0;
}
#else
int main(void) { return printf("test_thread_where: not run on this platform\n"), 0; }
#endif
