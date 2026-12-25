// (profiling) Sampling profiler for Windows. SAVAGEWIND_SAMPLE=<start s>:<seconds>[:<interval us>] suspends every
// guest thread each interval (default 1000 us) from <start> seconds after boot, for <seconds>, and records its host
// call stack (x64 unwind data: the game library and the runtime both have it). The samples go to
// build/samples.txt; tools/profile_samples.py turns them into self / inclusive time per function, recompiled game
// functions as f_<guest address>. A thread waiting in the kernel shows its wait; filter with the tool.
// Each round of samples starts with "R <ns> <presented frame>", so a stretch of frames can be looked at alone.
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#include <math.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#include "kernel.h"
#include "rt.h"

#ifdef _WIN32
#include <windows.h>
#define PSAPI_VERSION 2
#include <psapi.h>

#define MAX_THREADS 128
#define MAX_DEPTH 48

enum { SAMPLE_IDLE, SAMPLE_STARTING, SAMPLE_SAMPLING, SAMPLE_WRITING, SAMPLE_DONE,
       SAMPLE_MEMORY_ERROR, SAMPLE_FILE_ERROR, SAMPLE_THREAD_ERROR };
static atomic_int sample_state;
static struct { double start, seconds, us; } request;

const char *sampler_status(void) {
    static const char *const names[] = {"idle", "starting", "sampling", "writing", "done",
        "failed: allocation; retry a shorter capture", "failed: output; create a writable build folder and retry",
        "failed: worker creation; retry"};
    return names[atomic_load(&sample_state)];
}

// The loaded images (taken before any thread is suspended: listing them then could wait on a suspended thread's
// loader lock). Only their code is looked up and unwound: an address elsewhere (a stale frame) made
// RtlLookupFunctionEntry fault and took the game down.
static struct { uintptr_t lo, hi; } images[512];
#define STACK_COPY (64u << 10)  // (the frames nearest the leaf: enough to tell work from a wait)
static uint8_t stack_copy[STACK_COPY + 65536];  // (slack: an unwind may read a little past the end of the copy)
static int nimages;
static void images_list(void) {
    HMODULE mods[512];
    DWORD need = 0;
    nimages = 0;
    if (!EnumProcessModules(GetCurrentProcess(), mods, sizeof mods, &need)) return;
    for (DWORD i = 0; i < need / sizeof *mods && i < 512; i++) {
        MODULEINFO mi;
        if (GetModuleInformation(GetCurrentProcess(), mods[i], &mi, sizeof mi))
            images[nimages].lo = (uintptr_t)mi.lpBaseOfDll, images[nimages++].hi = (uintptr_t)mi.lpBaseOfDll + mi.SizeOfImage;
    }
}
static bool in_image(uintptr_t a) {
    for (int i = 0; i < nimages; i++) if (a >= images[i].lo && a < images[i].hi) return true;
    return false;
}

// A suspended thread's TEB: its NT_TIB says where its stack is (StackBase, the top, and StackLimit, how far down it is
// committed; the guard page lies below that). Asked for each time, not kept by handle: once a thread ends, its handle's
// value can name a later thread, and the ended one's TEB is unmapped. The second thread dump of a session read such a
// TEB and took the game down (#1841). thread_tib_init first, with no thread suspended (it may take the loader lock).
typedef LONG (NTAPI *QueryThread)(HANDLE, int, void *, ULONG, ULONG *);
static QueryThread query_thread;
static void thread_tib_init(void) {
    if (!query_thread) query_thread = (QueryThread)(void *)GetProcAddress(GetModuleHandleA("ntdll.dll"), "NtQueryInformationThread");
}
static NT_TIB *thread_tib(HANDLE h) {
    struct { LONG status; void *teb; uintptr_t pid, tid, affinity; LONG prio, base; } tbi;  // THREAD_BASIC_INFORMATION
    return query_thread && query_thread(h, 0, &tbi, sizeof tbi, NULL) >= 0 ? tbi.teb : NULL;
}

static void *sampler_main(void *arg) {
    (void)arg;
    double start = request.start, secs = request.seconds, us = request.us;
    plat_sleep_until_ns(plat_now_ns() + (uint64_t)(start * 1e9));
    size_t cap = 12u << 20, used = 0;  // words (96 MB), allocated up front: nothing may allocate while a thread is suspended
    uint64_t *buf = malloc(cap * sizeof *buf);
    if (!buf) { atomic_store(&sample_state, SAMPLE_MEMORY_ERROR); return NULL; }
    images_list();
    thread_tib_init();
    atomic_store(&sample_state, SAMPLE_SAMPLING);
    pthread_t host[MAX_THREADS];
    uint32_t handle[MAX_THREADS];
    uint64_t entry[MAX_THREADS];
    uint64_t end = plat_now_ns() + (uint64_t)(secs * 1e9), nsamples = 0;
    LOG("[sample] sampling every %.0f us for %.0f s\n", us, secs);
    for (uint64_t next = plat_now_ns(); plat_now_ns() < end; next += (uint64_t)(us * 1000)) {
        int n = kernel_running_threads(host, handle, entry, MAX_THREADS);
        if (used + 4 < cap) {  // a round marker: "R <ns> <presented frame>" in the file
            extern uint64_t renderer_present_count(void);
            buf[used++] = ~0ull;
            buf[used++] = 2;
            buf[used++] = plat_now_ns();
            buf[used++] = renderer_present_count();
        }
        for (int i = 0; i < n && used + MAX_DEPTH + 4 < cap; i++) {
            HANDLE h = (HANDLE)pthread_gethandle(host[i]);
            if (!h || SuspendThread(h) == (DWORD)-1) continue;
            CONTEXT ctx;
            memset(&ctx, 0, sizeof ctx);
            ctx.ContextFlags = CONTEXT_FULL;
            if (GetThreadContext(h, &ctx)) {
                size_t at = used;
                buf[used++] = handle[i];
                buf[used++] = 0;  // depth, filled below
                int d = 0;
                // The unwind runs on a copy of the stack (from rsp up, at most STACK_COPY bytes), with rsp and the
                // frame register moved into it: RtlVirtualUnwind then reads nothing but the copy, whatever state the
                // thread was caught in (a bad rsp or frame register made it fault and took the game down).
                NT_TIB *tib = thread_tib(h);
                DWORD64 rsp0 = ctx.Rsp, top = tib ? (DWORD64)(uintptr_t)tib->StackBase : 0;
                if (!tib || rsp0 < (DWORD64)(uintptr_t)tib->StackLimit) top = 0;  // (not on its own stack: the leaf only)
                size_t len = top > rsp0 ? (size_t)(top - rsp0 < STACK_COPY ? top - rsp0 : STACK_COPY) : 0;
                DWORD64 lo = (DWORD64)(uintptr_t)stack_copy, hi = lo + len, delta = lo - rsp0;
                if (len) memcpy(stack_copy, (void *)(uintptr_t)rsp0, len);
                ctx.Rsp += delta;
                while (d < MAX_DEPTH && ctx.Rip) {
                    buf[used++] = ctx.Rip;
                    d++;  // (counted here: every exit below leaves it matching what was stored)
                    if (!in_image(ctx.Rip) || ctx.Rsp < lo || ctx.Rsp + 16 > hi) break;
                    DWORD64 base = 0;
                    PRUNTIME_FUNCTION f = RtlLookupFunctionEntry(ctx.Rip, &base, NULL);
                    if (!f) {  // a leaf without unwind data: the return address is on top of the stack
                        ctx.Rip = *(DWORD64 *)ctx.Rsp;
                        ctx.Rsp += 8;
                        continue;
                    }
                    const uint8_t *ui = (const uint8_t *)(base + f->UnwindData);
                    unsigned freg = ui[3] & 15;
                    if (freg) {  // (a register restored from the stack holds a real stack address: move it)
                        DWORD64 *fv = &(&ctx.Rax)[freg];
                        if (*fv >= rsp0 && *fv < rsp0 + len) *fv += delta;
                        if (*fv < lo || *fv + 256 > hi) break;
                    }
                    void *hd = NULL;
                    DWORD64 fr = 0;
                    RtlVirtualUnwind(UNW_FLAG_NHANDLER, base, ctx.Rip, f, &ctx, &hd, &fr, NULL);
                }
                buf[at + 1] = (uint64_t)d;
                nsamples++;
            }
            ResumeThread(h);
        }
        uint64_t now = plat_now_ns();
        if (next > now) plat_sleep_until_ns(next);
        else next = now;
    }
    atomic_store(&sample_state, SAMPLE_WRITING);
    FILE *f = fopen("build/samples.txt", "w");
    if (f) {
        fprintf(f, "M exe %llx\nM swgame %llx\n", (unsigned long long)(uintptr_t)GetModuleHandleA(NULL),
                (unsigned long long)(uintptr_t)GetModuleHandleA("swgame.dll"));
        int n = kernel_running_threads(host, handle, entry, MAX_THREADS);
        for (int i = 0; i < n; i++) fprintf(f, "T %u %llx\n", handle[i], (unsigned long long)entry[i]);
        for (size_t p = 0; p < used;) {
            uint64_t th = buf[p], d = buf[p + 1];
            if (th == ~0ull) {
                fprintf(f, "R %llu %llu\n", (unsigned long long)buf[p + 2], (unsigned long long)buf[p + 3]);
                p += 2 + d;
                continue;
            }
            fprintf(f, "S %llu", (unsigned long long)th);
            for (uint64_t k = 0; k < d; k++) fprintf(f, " %llx", (unsigned long long)buf[p + 2 + k]);
            fputc('\n', f);
            p += 2 + d;
        }
        bool failed = ferror(f) != 0;
        if (fclose(f)) failed = true;
        if (failed) { free(buf); atomic_store(&sample_state, SAMPLE_FILE_ERROR); return NULL; }
    }
    if (!f) { free(buf); atomic_store(&sample_state, SAMPLE_FILE_ERROR); return NULL; }
    LOG("[sample] %llu samples written to build/samples.txt\n", (unsigned long long)nsamples);
    free(buf);
    atomic_store(&sample_state, SAMPLE_DONE);
    return NULL;
}

// Own the request until the worker has finished writing. No join, sleep or file I/O on the caller.
static const char *sampler_launch(double start, double seconds, double us) {
    int state = atomic_load(&sample_state);
    do {
        if (state >= SAMPLE_STARTING && state <= SAMPLE_WRITING)
            return "already active; use sample status and wait for completion";
    } while (!atomic_compare_exchange_weak(&sample_state, &state, SAMPLE_STARTING));
    request.start = start;
    request.seconds = seconds;
    request.us = us;
    pthread_t th;
    if (pthread_create(&th, NULL, sampler_main, NULL)) {
        atomic_store(&sample_state, SAMPLE_THREAD_ERROR);
        return "cannot start worker; retry";
    }
    pthread_detach(th);
    return NULL;
}

const char *sampler_request(double seconds, unsigned interval_us) {
    if (!isfinite(seconds) || seconds < 0.001 || seconds > 3600 || interval_us < 100 || interval_us > 1000000)
        return "use seconds 0.001-3600 and interval_us 100-1000000";
    return sampler_launch(0, seconds, interval_us);
}

__attribute__((constructor)) static void sampler_start(void) {
    const char *e = getenv("SAVAGEWIND_SAMPLE");
    if (!e) return;
    double start = 0, secs = 0, us = 1000;
    sscanf(e, "%lf:%lf:%lf", &start, &secs, &us);
    if (!isfinite(start) || !isfinite(secs) || !isfinite(us) || start < 0 || secs <= 0 || us <= 0 ||
        start >= 1e9 || secs >= 1e9 || us >= 1e12) return;
    (void)sampler_launch(start, secs, us);
}
// Where a guest thread's host thread is now (the hang watch's thread dump, runtime/kernel.c): its host stack, the
// innermost frames, each as a recompiled game function (f_<guest address>+offset) or a module and offset. Nothing is
// allocated while the thread is suspended (it may hold the heap's lock): the function index is built first.
// The thread asking is left out, by its id: the loading watch dumps from the game's own main thread, and that compared
// its real handle with GetCurrentThread's pseudo-handle, never equal, so it suspended itself with the kernel lock held
// and the whole game froze on a loading screen that had only been slow (#1514: 90 s on a cold start).
int sampler_thread_where(pthread_t host, char *out, size_t n) {
    extern bool dispatch_host_fn(uintptr_t pc, uint64_t *guest, uintptr_t *off);
    static uint8_t copy[(64u << 10) + 65536];
    uint64_t guest;
    uintptr_t off;
    HANDLE h = (HANDLE)pthread_gethandle(host);
    if (!h || GetThreadId(h) == GetCurrentThreadId() || n < 2) return 0;
    (void)dispatch_host_fn(0, &guest, &off);  // (builds the index now, not while a thread is suspended)
    images_list();
    thread_tib_init();
    if (SuspendThread(h) == (DWORD)-1) return 0;
    DWORD64 pcs[8];
    int d = 0;
    CONTEXT ctx;
    memset(&ctx, 0, sizeof ctx);
    ctx.ContextFlags = CONTEXT_FULL;
    if (GetThreadContext(h, &ctx)) {  // (as sampler_main: the unwind reads only a copy of the stack)
        NT_TIB *tib = thread_tib(h);
        DWORD64 rsp0 = ctx.Rsp, top = tib ? (DWORD64)(uintptr_t)tib->StackBase : 0;
        if (!tib || rsp0 < (DWORD64)(uintptr_t)tib->StackLimit) top = 0;
        size_t len = top > rsp0 ? (size_t)(top - rsp0 < (64u << 10) ? top - rsp0 : (64u << 10)) : 0;
        DWORD64 lo = (DWORD64)(uintptr_t)copy, hi = lo + len, delta = lo - rsp0;
        if (len) memcpy(copy, (void *)(uintptr_t)rsp0, len);
        ctx.Rsp += delta;
        while (d < 8 && ctx.Rip) {
            pcs[d++] = ctx.Rip;
            if (!in_image(ctx.Rip) || ctx.Rsp < lo || ctx.Rsp + 16 > hi) break;
            DWORD64 base = 0;
            PRUNTIME_FUNCTION f = RtlLookupFunctionEntry(ctx.Rip, &base, NULL);
            if (!f) {
                ctx.Rip = *(DWORD64 *)ctx.Rsp;
                ctx.Rsp += 8;
                continue;
            }
            const uint8_t *ui = (const uint8_t *)(base + f->UnwindData);
            unsigned freg = ui[3] & 15;
            if (freg) {
                DWORD64 *fv = &(&ctx.Rax)[freg];
                if (*fv >= rsp0 && *fv < rsp0 + len) *fv += delta;
                if (*fv < lo || *fv + 256 > hi) break;
            }
            void *hd = NULL;
            DWORD64 fr = 0;
            RtlVirtualUnwind(UNW_FLAG_NHANDLER, base, ctx.Rip, f, &ctx, &hd, &fr, NULL);
        }
    }
    ResumeThread(h);
    uintptr_t exe = (uintptr_t)GetModuleHandleA(NULL), game = (uintptr_t)GetModuleHandleA("swgame.dll");
    size_t at = 0;
    out[0] = 0;
    for (int i = 0; i < d && at + 48 < n; i++) {
        uintptr_t pc = (uintptr_t)pcs[i];
        const char *sep = i ? " < " : "";
        if (dispatch_host_fn(pc, &guest, &off))
            at += (size_t)snprintf(out + at, n - at, "%sf_%llx+%llx", sep, (unsigned long long)guest, (unsigned long long)off);
        else if (game && pc >= game && pc < game + 0x40000000)
            at += (size_t)snprintf(out + at, n - at, "%sswgame+%llx", sep, (unsigned long long)(pc - game));
        else if (pc >= exe && pc < exe + 0x10000000)
            at += (size_t)snprintf(out + at, n - at, "%sexe+%llx", sep, (unsigned long long)(pc - exe));
        else
            at += (size_t)snprintf(out + at, n - at, "%s%llx", sep, (unsigned long long)pc);
    }
    return d;
}
#elif defined(__linux__)
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <execinfo.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <signal.h>
#include <sys/syscall.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

#define WHERE_SIGNAL (SIGRTMIN + 7)   // (prof_sampler.c has SIGRTMIN + 6)
#define WHERE_WAIT_MS 100             // the longest wait for one thread's answer
#define WHERE_DEPTH 16                // frames written, innermost first
#define WHERE_BT 64                   // frames the handler records
#define WHERE_ANSWERED 1024           // tids sampler_thread_where answered since the last dump

_Static_assert(ATOMIC_INT_LOCK_FREE == 2, "the signal handler needs lock-free int atomics");

// One slot for the request in flight: req is 0 free, the positive request number pending, or -1 claimed by the handler.
// done is set after the handler wrote its answer; dead marks a claimed request that never finished (never reused).
static struct {
    atomic_int req;
    atomic_int done;
    atomic_int dead;
    int tid;
    uintptr_t pc;
    int nbt;
    void *bt[WHERE_BT];
} where_slot;

static pthread_mutex_t where_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_once_t where_once = PTHREAD_ONCE_INIT;
static bool where_ready;
static uint32_t where_request;
static uintptr_t where_exe;
static int where_answered[WHERE_ANSWERED], where_nanswered;

extern bool dispatch_host_fn(uintptr_t pc, uint64_t *guest, uintptr_t *off);

static void where_handler(int sig, siginfo_t *si, void *uc_) {
    (void)sig;
    if (si->si_code != SI_QUEUE || si->si_pid != getpid()) return;
    int req = si->si_value.sival_int;
    if (req <= 0) return;
    int expected = req;
    if (!atomic_compare_exchange_strong_explicit(&where_slot.req, &expected, -1,
                                                 memory_order_acq_rel, memory_order_relaxed))
        return;
    int saved_errno = errno;
    ucontext_t *uc = uc_;
    uintptr_t pc = 0;
#if defined(__x86_64__)
    pc = (uintptr_t)uc->uc_mcontext.gregs[REG_RIP];
#elif defined(__aarch64__)
    pc = (uintptr_t)uc->uc_mcontext.pc;
#else
    (void)uc;
#endif
    where_slot.tid = (int)syscall(SYS_gettid);
    where_slot.pc = pc;
    where_slot.nbt = backtrace(where_slot.bt, WHERE_BT);
    atomic_store_explicit(&where_slot.done, 1, memory_order_release);
    errno = saved_errno;
}

static void where_init(void) {
    void *warmup[1];
    (void)backtrace(warmup, 1);  // (loads the unwinder before the handler can call it)
    Dl_info own;
    if (dladdr((void *)where_init, &own)) where_exe = (uintptr_t)own.dli_fbase;
    struct sigaction old, sa;
    if (WHERE_SIGNAL > SIGRTMAX || sigaction(WHERE_SIGNAL, NULL, &old) || old.sa_handler != SIG_DFL) return;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = where_handler;
    sa.sa_flags = SA_SIGINFO | SA_RESTART | SA_ONSTACK;
    sigemptyset(&sa.sa_mask);
    where_ready = sigaction(WHERE_SIGNAL, &sa, NULL) == 0;
}

static void where_frame(uintptr_t addr, char *text, size_t n) {
    Dl_info di;
    uint64_t guest;
    uintptr_t off;
    if (!dladdr((void *)addr, &di) || !di.dli_fbase) {
        snprintf(text, n, "%llx", (unsigned long long)addr);
        return;
    }
    const char *path = di.dli_fname ? di.dli_fname : "";
    const char *base = strrchr(path, '/');
    base = base ? base + 1 : path;
    if (base[0] && strstr(base, "swgame") && dispatch_host_fn(addr, &guest, &off))
        snprintf(text, n, "f_%llx+%llx", (unsigned long long)guest, (unsigned long long)off);
    else if ((uintptr_t)di.dli_fbase == where_exe || !di.dli_sname || !di.dli_sname[0])
        snprintf(text, n, "%s+%llx", base, (unsigned long long)(addr - (uintptr_t)di.dli_fbase));
    else
        snprintf(text, n, "%s!%s+%llx", base, di.dli_sname,
                 (unsigned long long)(addr - (uintptr_t)di.dli_saddr));
}

static int where_format(uintptr_t pc, void *const *bt, int nbt, char *out, size_t n) {
    if (n) out[0] = 0;
    int start = -1;
    for (int i = 0; i < nbt; i++)
        if ((uintptr_t)bt[i] == pc) { start = i; break; }
    int count = start < 0 ? 1 : nbt - start;
    int wrote = 0;
    size_t at = 0;
    for (int k = 0; k < count && wrote < WHERE_DEPTH; k++) {
        uintptr_t addr = start < 0 ? pc : (uintptr_t)bt[start + k];
        if (!addr) continue;
        char text[1024];
        where_frame(addr, text, sizeof text);
        const char *sep = wrote ? " < " : "";
        size_t need = strlen(sep) + strlen(text);
        if (!n || at + need + 1 > n) break;
        memcpy(out + at, sep, strlen(sep));
        at += strlen(sep);
        memcpy(out + at, text, strlen(text) + 1);
        at += strlen(text);
        wrote++;
    }
    return wrote;
}

static long long where_now_us(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (long long)t.tv_sec * 1000000LL + (long long)t.tv_nsec / 1000;
}

static int where_await(int req, int send_error, char *out, size_t n) {
    if (n) out[0] = 0;
    if (send_error) {
        int expected = req;
        atomic_compare_exchange_strong_explicit(&where_slot.req, &expected, 0,
                                                memory_order_acq_rel, memory_order_relaxed);
        return 0;
    }
    bool answered = false;
    for (int waits = 0; waits < 2 && !answered; waits++) {
        long long start = where_now_us();
        for (;;) {
            if (atomic_load_explicit(&where_slot.done, memory_order_acquire)) { answered = true; break; }
            if (where_now_us() - start >= WHERE_WAIT_MS * 1000LL) break;
            struct timespec pause = {0, 100000};  // 100 us
            nanosleep(&pause, NULL);
        }
        if (answered) break;
        int expected = req;
        if (atomic_compare_exchange_strong_explicit(&where_slot.req, &expected, 0,
                                                    memory_order_acq_rel, memory_order_relaxed))
            return 0;  // unclaimed: withdrawn
    }
    if (!answered) answered = atomic_load_explicit(&where_slot.done, memory_order_acquire) != 0;
    if (answered) {
        int frames = where_format(where_slot.pc, where_slot.bt, where_slot.nbt, out, n);
        atomic_store_explicit(&where_slot.done, 0, memory_order_relaxed);
        atomic_store_explicit(&where_slot.req, 0, memory_order_release);
        return frames;
    }
    atomic_store_explicit(&where_slot.dead, 1, memory_order_release);
    return 0;
}

// Caller holds where_lock.
static int where_begin(int *req_out) {
    pthread_once(&where_once, where_init);
    if (!where_ready) return 0;
    if (atomic_load_explicit(&where_slot.dead, memory_order_acquire)) return 0;
    if (where_request == 0x7fffffffu) {
        atomic_store_explicit(&where_slot.dead, 1, memory_order_release);
        return 0;
    }
    int req = (int)++where_request;
    atomic_store_explicit(&where_slot.done, 0, memory_order_relaxed);
    atomic_store_explicit(&where_slot.req, req, memory_order_release);
    *req_out = req;
    return 1;
}

// Caller holds where_lock.
static bool where_was_answered(int tid) {
    for (int i = 0; i < where_nanswered; i++)
        if (where_answered[i] == tid) return true;
    return false;
}

int sampler_thread_where(pthread_t host, char *out, size_t n) {
    if (n) out[0] = 0;
    int frames = 0;
    pthread_mutex_lock(&where_lock);
    int req;
    if (where_begin(&req)) {
        union sigval value;
        memset(&value, 0, sizeof value);
        value.sival_int = req;
        int sent = pthread_sigqueue(host, WHERE_SIGNAL, value);
        frames = where_await(req, sent, out, n);
        if (frames > 0 && where_nanswered < WHERE_ANSWERED)
            where_answered[where_nanswered++] = where_slot.tid;
    }
    pthread_mutex_unlock(&where_lock);
    return frames;
}

static int where_ask_tid(int tid, char *out, size_t n, int *send_error) {
    if (n) out[0] = 0;
    *send_error = 0;
    int frames = 0;
    pthread_mutex_lock(&where_lock);
    int req;
    if (where_begin(&req)) {
        siginfo_t info;
        memset(&info, 0, sizeof info);
        info.si_code = SI_QUEUE;
        info.si_pid = getpid();
        info.si_uid = getuid();
        info.si_value.sival_int = req;
        long rc = syscall(SYS_rt_tgsigqueueinfo, getpid(), tid, WHERE_SIGNAL, &info);
        int err = rc == 0 ? 0 : errno;
        *send_error = err;
        frames = where_await(req, err, out, n);
    }
    pthread_mutex_unlock(&where_lock);
    return frames;
}

static bool where_thread_name(int tid, char *name, size_t n) {
    char path[64];
    snprintf(path, sizeof path, "/proc/self/task/%d/comm", tid);
    int fd = open(path, O_RDONLY);
    if (fd < 0) return false;
    ssize_t len;
    do len = read(fd, name, n - 1); while (len < 0 && errno == EINTR);
    close(fd);
    if (len <= 0) return false;
    name[len] = 0;
    size_t l = strlen(name);
    while (l && (name[l - 1] == '\n' || name[l - 1] == '\r')) name[--l] = 0;
    return true;
}

void sampler_other_threads(void) {
    long long start = where_now_us();
    int total = 0, no_answer = 0;
    DIR *dir = opendir("/proc/self/task");
    if (dir) {
        struct dirent *de;
        while ((de = readdir(dir))) {
            const char *p = de->d_name;
            if (*p < '0' || *p > '9') continue;
            char *end;
            long tid_l = strtol(p, &end, 10);
            if (*end || tid_l <= 0 || tid_l > INT_MAX) continue;
            int tid = (int)tid_l;
            pthread_mutex_lock(&where_lock);
            bool answered = where_was_answered(tid);
            pthread_mutex_unlock(&where_lock);
            if (answered) continue;
            char name[64];
            if (!where_thread_name(tid, name, sizeof name)) continue;  // gone
            char out[1024];
            int send_error = 0;
            int frames = where_ask_tid(tid, out, sizeof out, &send_error);
            if (send_error == ESRCH) continue;  // gone between the name and the signal
            total++;
            if (frames > 0) {
                LOG("[threads] other %d %s: %s\n", tid, name, out);
            } else {
                no_answer++;
                LOG("[threads] other %d %s: no answer\n", tid, name);
            }
        }
        closedir(dir);
    }
    long long ms = (where_now_us() - start) / 1000;
    LOG("[threads] others: %d threads, %d without an answer, %lld ms\n", total, no_answer, ms);
    pthread_mutex_lock(&where_lock);
    where_nanswered = 0;
    pthread_mutex_unlock(&where_lock);
}
#else
int sampler_thread_where(pthread_t host, char *out, size_t n) {
    (void)host;
    if (n) out[0] = 0;
    return 0;
}
#endif

#ifndef _WIN32
const char *sampler_status(void) { return "unsupported: Windows only"; }
const char *sampler_request(double seconds, unsigned interval_us) {
    (void)seconds; (void)interval_us;
    return "runtime sampling needs Windows; run the Windows build and use sample start <seconds> [interval_us]";
}
#endif

#ifndef __linux__
void sampler_other_threads(void) {}
#endif
