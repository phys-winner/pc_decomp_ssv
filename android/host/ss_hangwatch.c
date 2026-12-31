/* A picture that stopped. When the game thread hands over no frame for STALL_NS while the app is in the foreground, the log
 * gets what every thread of the process does (state, CPU time and call addresses, which llvm-symbolizer resolves with the
 * unstripped library of the same build ID), what the guest threads wait for, and where the render ring stands. Then all
 * waiters are woken: each of them looks at its condition again, so a wake-up that was lost costs seconds, not the race.
 * Per frame it costs one relaxed store. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE   /* process_vm_readv */
#endif
#include "host.h"
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

#define SECOND 1000000000ull
#define STALL_NS (5 * SECOND)
#define PAUSED_STALL_NS (5 * SECOND / 2)   /* the player may leave a dead picture sooner than STALL_NS */
#define REPORTS 6                          /* per process start */
#define STALL_REPORTS 2
#define UNPARKED_REPORTS 2
#define KICKS 6                            /* per stall */
#define FRAMES 40

extern uint64_t void_audio_pause_state(void);
extern _Atomic uint32_t void_android_parks;
extern int void_android_should_park(void);
extern _Atomic int void_android_window_waits;
extern uint64_t d3d_rt_done(void);
extern void void_hang_threads(void), void_hang_wake(void), void_hang_test(void), d3d_rt_hang_report(void), d3d_rt_hang_wake(void);

static _Atomic uint32_t game_frames, shown_frames;
static _Atomic int started;
static uint32_t test_frame;                /* SS_HANG_TEST: the game thread loses a wake-up at this frame */

static struct {
    _Atomic int state;                     /* 0 idle, 1 asked, 2 being written, 3 written */
    _Atomic int tid;
    int count;
    uintptr_t pc[FRAMES];
} answer;

static void on_ask(int signo, siginfo_t *info, void *context)
{
    (void)signo; (void)info;
    int saved = errno, asked = 1;
    if (atomic_load(&answer.tid) == (int)syscall(SYS_gettid) && atomic_compare_exchange_strong(&answer.state, &asked, 2)) {
        int n = 0;
#if defined(__aarch64__)
        const ucontext_t *uc = context;
        uintptr_t fp = (uintptr_t)uc->uc_mcontext.regs[29];
        pid_t self = getpid();
        answer.pc[n++] = (uintptr_t)uc->uc_mcontext.pc;
        answer.pc[n++] = (uintptr_t)uc->uc_mcontext.regs[30];
        /* x29 may hold anything in foreign code: the kernel reads the records, so a bad one ends the walk, not the game. */
        while (n < FRAMES && fp && !(fp & 7)) {
            uintptr_t record[2] = { 0, 0 };
            struct iovec to = { record, sizeof record }, from = { (void *)fp, sizeof record };
            if (process_vm_readv(self, &to, 1, &from, 1, 0) != (ssize_t)sizeof record || !record[1]) break;
            answer.pc[n++] = record[1];
            if (record[0] <= fp) break;
            fp = record[0];
        }
#else
        (void)context;
#endif
        answer.count = n;
        atomic_store(&answer.state, 3);
    }
    errno = saved;
}

static void nap_ms(long ms)
{
    struct timespec t = { ms / 1000, (ms % 1000) * 1000000L };
    nanosleep(&t, NULL);
}

static int ask(int tid)
{
    atomic_store(&answer.tid, tid);
    atomic_store(&answer.state, 1);
    if (syscall(SYS_tgkill, getpid(), tid, SIGUSR2)) { atomic_store(&answer.state, 0); return 0; }
    for (int i = 0; i < 60 && atomic_load(&answer.state) != 3; ++i) nap_ms(2);
    int asked = 1;
    if (atomic_compare_exchange_strong(&answer.state, &asked, 0)) return 0;   /* stuck in the kernel, or masks the signal */
    for (int i = 0; i < 100 && atomic_load(&answer.state) != 3; ++i) nap_ms(1);
    int written = atomic_load(&answer.state) == 3;
    atomic_store(&answer.state, 0);
    return written;
}

/* The executable mappings, read once per report: dladdr takes the linker's lock, which a hung thread may hold. */
typedef struct { uintptr_t from, to, offset; char name[40]; } mapping;
static mapping maps[512];
static int map_count;
static uintptr_t own_base;
uintptr_t ss_hangwatch_offset(uintptr_t pc) { return pc > own_base ? pc - own_base : 0; }

static void read_maps(void)
{
    map_count = 0;
    FILE *f = fopen("/proc/self/maps", "re");
    if (!f) return;
    char line[600];
    while (map_count < (int)(sizeof maps / sizeof maps[0]) && fgets(line, sizeof line, f)) {
        unsigned long from, to, offset;
        char mode[8];
        int at = 0;
        if (sscanf(line, "%lx-%lx %7s %lx %*s %*s %n", &from, &to, mode, &offset, &at) < 4 || mode[2] != 'x') continue;
        char *path = line + (at ? (size_t)at : strlen(line));
        path[strcspn(path, "\n")] = 0;
        char *slash = strrchr(path, '/');
        mapping *m = &maps[map_count++];
        m->from = from; m->to = to; m->offset = offset;
        snprintf(m->name, sizeof m->name, "%s", slash ? slash + 1 : path);
    }
    fclose(f);
}

static const mapping *mapping_of(uintptr_t pc)
{
    for (int i = 0; i < map_count; ++i) if (pc >= maps[i].from && pc < maps[i].to) return &maps[i];
    return NULL;
}

static int read_small(const char *path, char *out, size_t size)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    ssize_t n = fd < 0 ? -1 : read(fd, out, size - 1);
    if (fd >= 0) close(fd);
    out[n > 0 ? n : 0] = 0;
    return n > 0;
}

static void report_threads(void)
{
    read_maps();
    const mapping *own = mapping_of((uintptr_t)report_threads);
    DIR *tasks = opendir("/proc/self/task");
    if (!tasks) return;
    int self = (int)syscall(SYS_gettid);
    struct dirent *entry;
    while ((entry = readdir(tasks))) {
        int tid = atoi(entry->d_name);
        if (tid <= 0 || tid == self) continue;
        char path[64], stat[512], name[32] = "?", state = '?';
        unsigned long user = 0, system = 0;
        snprintf(path, sizeof path, "/proc/self/task/%d/stat", tid);
        if (!read_small(path, stat, sizeof stat)) continue;
        char *opened = strchr(stat, '('), *closed = strrchr(stat, ')');
        if (opened && closed > opened) {
            snprintf(name, sizeof name, "%.*s", (int)(closed - opened - 1), opened + 1);
            sscanf(closed + 1, " %c %*d %*d %*d %*d %*d %*u %*u %*u %*u %*u %lu %lu", &state, &user, &system);
        }
        char line[1400] = " no answer";
        int inside = 0;
        if (ask(tid)) {
            size_t n = 0;
            for (int i = 0; i < answer.count && n < sizeof line - 80; ++i) {
                uintptr_t pc = answer.pc[i];
                const mapping *m = mapping_of(pc);
                if (m && m == own) { inside = 1; n += (size_t)snprintf(line + n, sizeof line - n, " +%lx", (unsigned long)(pc - own_base)); }
                else if (m) n += (size_t)snprintf(line + n, sizeof line - n, " %s:%lx", m->name, (unsigned long)(pc - m->from + m->offset));
                else n += (size_t)snprintf(line + n, sizeof line - n, " ?%lx", (unsigned long)pc);
            }
        }
        if (!inside) line[160] = 0;   /* threads of the system and of the driver: one short line */
        void_log("[hang] thread %d %s %c cpu=%lu+%lu:%s", tid, name, state, user, system, line);
    }
    closedir(tasks);
}

static void report(const char *when, uint64_t stalled_ns)
{
    void_log("[hang] at %.1f s: no frame for %.1f s (%s): game frames %u, shown %u", (double)void_monotonic_ns() / 1e9,
             (double)stalled_ns / 1e9, when, atomic_load(&game_frames), atomic_load(&shown_frames));
    d3d_rt_hang_report();
    void_hang_threads();
    report_threads();
    void_log("[hang] end of report");
    void_log_flush();
}

static void *watch(void *unused)
{
    (void)unused;
    pthread_setname_np(pthread_self(), "ss-hangwatch");
    uint32_t seen = atomic_load(&game_frames);
    uint64_t since = void_monotonic_ns(), last_frame = since, reported_at = 0;
    int reports = 0, unparked_reports = 0, kicks = 0, was_paused = 0, park_checked = 0;
    uint32_t parks = 0;
    uint64_t done = 0;
    int stall_reports = 0;
    for (;;) {
        nap_ms(1000);
        uint64_t now = void_monotonic_ns();
        uint32_t frames = atomic_load_explicit(&game_frames, memory_order_relaxed);
        int paused = (int)(void_audio_pause_state() & 1u);
        if (frames != seen) {
            if (kicks) void_log("[hang] frames again after %.1f s, %d wake-ups", (double)(now - since) / 1e9, kicks);
            seen = frames; since = last_frame = now; kicks = stall_reports = 0; done = d3d_rt_done(); reported_at = 0; was_paused = paused;
            parks = atomic_load_explicit(&void_android_parks, memory_order_relaxed); park_checked = 0;
            continue;
        }
        /* Records still finish: a load that builds many programs is slow, not hung (4.7 s of a 5.2 s gap on the BOOX). */
        uint64_t ran = d3d_rt_done();
        int rendering = ran != done;
        done = ran;
        if (rendering && !kicks) since = now;
        if (paused) {
            /* A paused game shows no frames. Report only a stall that was there before the pause. */
            if (!was_paused && !reported_at && now - since >= PAUSED_STALL_NS && reports < REPORTS) {
                ++reports;
                report("before the pause", now - since);
                park_checked = 1;
            }
            /* The player may leave before the stall is long enough for that. A game that is well parks within a frame of the
             * pause; a long loading step may look like a stall here and costs log lines only. */
            uint32_t parked = atomic_load_explicit(&void_android_parks, memory_order_relaxed);
            if (!was_paused) { parks = parked; park_checked |= !void_android_should_park(); }
            else if (!park_checked && !rendering) {
                park_checked = 1;
                /* With the screen off the render thread can reach the missing surface first and wait for the next one. The
                 * game thread then waits for it in its last frame instead of parking: healthy (BOOX, 2026-12-31). */
                if (parked == parks && void_android_should_park() && unparked_reports < UNPARKED_REPORTS &&
                    !atomic_load_explicit(&void_android_window_waits, memory_order_relaxed)) {
                    ++unparked_reports;
                    report("paused, the game thread did not park", now - last_frame);
                }
            }
            was_paused = 1; since = now; reported_at = 0;
            continue;
        }
        if (was_paused) { was_paused = park_checked = 0; since = now; continue; }
        if (now - since < STALL_NS) continue;
        if (reports < REPORTS && stall_reports < STALL_REPORTS && (!reported_at || now - reported_at >= 15 * SECOND)) {
            ++reports; ++stall_reports;
            report("foreground", now - since);
            reported_at = now;
        }
        if (kicks < KICKS) {
            if (!kicks++) void_log("[hang] waking every waiter");
            void_hang_wake();
            d3d_rt_hang_wake();
        }
    }
    return NULL;
}

void ss_hangwatch_game_frame(void)
{
    uint32_t frame = atomic_load_explicit(&game_frames, memory_order_relaxed) + 1;
    atomic_store_explicit(&game_frames, frame, memory_order_relaxed);
    if (__builtin_expect(test_frame && frame == test_frame, 0)) void_hang_test();
    if (__builtin_expect(!atomic_load_explicit(&started, memory_order_relaxed), 0) && !atomic_exchange(&started, 1)) {
        const char *off = getenv("SS_HANGWATCH"), *test = getenv("SS_HANG_TEST");
        if (test) test_frame = (uint32_t)atoi(test);
        if (off && !strcmp(off, "0")) return;
        struct sigaction ask_action, old;
        memset(&ask_action, 0, sizeof ask_action);
        ask_action.sa_sigaction = on_ask;
        ask_action.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_RESTART;
        sigemptyset(&ask_action.sa_mask);
        if (sigaction(SIGUSR2, NULL, &old) || (old.sa_handler != SIG_DFL && old.sa_handler != SIG_IGN) ||
            sigaction(SIGUSR2, &ask_action, NULL)) {
            void_log("[hang] watch off: SIGUSR2 is taken");
            return;
        }
        Dl_info own;
        if (dladdr((void *)report_threads, &own)) own_base = (uintptr_t)own.dli_fbase;
        pthread_t thread;
        if (!pthread_create(&thread, NULL, watch, NULL)) pthread_detach(thread);
    }
}

void ss_hangwatch_shown_frame(void)
{
    atomic_store_explicit(&shown_frames, atomic_load_explicit(&shown_frames, memory_order_relaxed) + 1, memory_order_relaxed);
}
