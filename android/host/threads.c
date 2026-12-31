/* copied from crashday/android/host/threads.c 2026-12-05, adapted for split_second_pc */
/* Guest threads, the machine lock, handles and Win32 synchronization.
 *
 * One host pthread per guest thread. Only the thread holding the machine runs
 * lifted code or touches the global register file; a host call that blocks
 * releases the machine around the wait (void_blocking_begin/end), and lifted
 * loops hand it over periodically (recomp_yield_hook), as native32 did on
 * Windows. The default lock directly wakes one FIFO successor; the original
 * broadcast ticket lock remains an explicit A/B control. A yield reserves its
 * return before handing over, so it cannot hide a waiting contender. */
#define _GNU_SOURCE
#include "host.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sched.h>
#include <setjmp.h>
#include <time.h>
#include <unistd.h>
#include <sys/syscall.h>
#include <sys/resource.h>
#include <dlfcn.h>
#include <stdatomic.h>
#include <unwind.h>
#include <dirent.h>

#define TLS_SLOTS 1088
#define STATIC_TLS_MODULES 64
#define GUEST_STACK_DEFAULT (1u << 20)
#define HOST_STACK_SIZE (32u << 20)

#if SS_PARALLEL_GUEST_BUILD
typedef struct {
    uintptr_t object, caller, offset;
    uint64_t ns, blocks;
    int kind, manual, signaller;
} wait_attr_row;
#endif

struct void_thread {
    void_regs regs;
    struct recomp_cpu cpu;           /* live register file (void_cpu) */
#if SS_PARALLEL_GUEST_BUILD
    struct { uint32_t depth; const char *site; } host_state;   /* struct void_host_state of core.c: must follow cpu */
#endif
    int depth;
    uint32_t id;
    uint32_t tib, peb;
    uint32_t stack_lo, stack_hi;
    uint32_t last_error;
    uint32_t tls[TLS_SLOTS];
    uint32_t static_tls;
    void_object *object;
    uint32_t start, param;
    uint32_t exit_code;
    uint32_t affinity_mask, virtual_cpu;
    int suspended;
    int guest_owned;                 /* created by CreateThread */
    jmp_buf exit_jb;
    int exit_armed;
    pthread_t pt;
    struct void_thread *next_thread;   /* every guest thread, for TLS slot resets */
    int exited;                        /* thread_main is done with it (CreateThread threads) */
    uint32_t tls_alloc[STATIC_TLS_MODULES];   /* static TLS block allocations, for reclamation */
#if SS_PARALLEL_GUEST_BUILD
    _Atomic uint64_t tt_values[13];
    uint64_t tt_previous[13], tt_cpu_previous, attr_cpu_previous;
    wait_attr_row attr_rows[64];
    uint64_t attr_dropped;
    clockid_t tt_clock;
    pid_t tt_tid;
    int tt_live;
#endif
    /* Values the wait and hand-over paths use at every call. As TLS variables each use cost a call of the TLS emulation
     * (about 55 instructions; the port targets API 26, which has no ELF TLS). */
    int owned;                       /* this thread may run guest code now */
    int profile;                     /* machine_profile(): 0 not read yet, 1 off, 2 on */
    int enter_host_locked;
    uint32_t blocked_depth;          /* host lock depth given up by the blocking call in progress */
    uint32_t blocked_cs;             /* critical section it sleeps on, for the report of a hang */
    pthread_cond_t wait_cond;        /* zeroed by calloc, which is bionic's PTHREAD_COND_INITIALIZER */
};

#if SS_PARALLEL_GUEST_BUILD
_Static_assert(offsetof(struct void_thread, host_state) == offsetof(struct void_thread, cpu) + sizeof(struct recomp_cpu), "host_state follows cpu");
extern void void_host_state_bind(void *);
extern void void_host_state_unbind(void *);
#endif

static struct void_thread *all_threads;
static pthread_mutex_t threads_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_once_t cpu_model_once = PTHREAD_ONCE_INIT;
static uint32_t guest_cpu_count, guest_system_mask, guest_process_mask;

static void cpu_model_init(void)
{
    long count = sysconf(_SC_NPROCESSORS_CONF);
    if (count < 1) count = 1;
    if (count > 32) count = 32;
    guest_cpu_count = (uint32_t)count;
    guest_system_mask = (uint32_t)((1ull << count) - 1);
    guest_process_mask = guest_system_mask;
}

/* Guest virtual CPU eligibility is separate from pin_guest_thread's Android
 * strong-core placement. Virtual CPUs are multiplexed by the machine lock. */
uint32_t void_guest_cpu_count(void) { pthread_once(&cpu_model_once, cpu_model_init); return guest_cpu_count; }
uint32_t void_guest_cpu_system_mask(void) { pthread_once(&cpu_model_once, cpu_model_init); return guest_system_mask; }

static void select_virtual_cpu(void_thread *thread)
{
    if (!(thread->affinity_mask & (1u << thread->virtual_cpu)))
        thread->virtual_cpu = (uint32_t)__builtin_ctz(thread->affinity_mask);
}

static __thread void_thread *t_self_tls;
#if SS_PARALLEL_GUEST_BUILD && defined(VOID_CPU_TLS) && defined(__aarch64__)
/* A thread that has entered the guest finds its record with one register read: void_cpu() points at the cpu member of
 * it from void_cpu_bind (after t_self_tls is set) to void_cpu_unbind (after its last use). Out of line for the others,
 * because the compiler fetches the address of a TLS variable before it tests the condition. */
static __attribute__((noinline)) void_thread *self_unbound(void) { return t_self_tls; }
static inline __attribute__((always_inline)) void_thread *self_now(void)
{
    /* Not void_cpu(): its asm hides the load, so the compiler may give a use after void_cpu_bind the NULL read here before
     * it. As a plain C load it is ordered with the stores of bind and unbind. */
    void **tls;
    __asm__("mrs %0, tpidr_el0" : "=r"(tls));
    struct recomp_cpu *cpu = (struct recomp_cpu *)tls[void_cpu_tls_offset / sizeof(void *)];
    if (__builtin_expect(cpu != NULL, 1)) return (void_thread *)((char *)cpu - offsetof(void_thread, cpu));
    return self_unbound();
}
#define t_self (self_now())
/* In the body of a thunk: its arguments were read through the CPU struct already, so this thread has one. */
#define self_guest() ((void_thread *)((char *)void_cpu() - offsetof(void_thread, cpu)))
#else
#define t_self t_self_tls
#define self_guest() void_thread_self()
#endif
static pthread_mutex_t mlock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t mcond = PTHREAD_COND_INITIALIZER;
/* One resident TLS waiter per host thread. All queue links and predicates
 * are protected by mlock. Yield enqueues its return before passing ownership. */
typedef struct machine_waiter {
    pthread_cond_t cond;
    struct machine_waiter *next;
    int ready;
    _Atomic int published; /* visible to a waiter that dropped mlock to spin */
    uint64_t signaled_ns;
} machine_waiter;
static __thread machine_waiter waiter_storage = { .cond = PTHREAD_COND_INITIALIZER };
static __thread machine_waiter *my_waiter;
static machine_waiter *machine_head, *machine_tail;
static int machine_busy;
static pthread_once_t machine_config_once = PTHREAD_ONCE_INIT;
static int machine_direct;
static int wait_direct;
static int wait_ready_inline;
static int jobwait_enabled;
static int jobwait_diagnostics;
static __thread int jobwait_active;
static uint64_t jobwait_hits, jobwait_falls;
static int machine_priority;
#if SS_PARALLEL_GUEST_BUILD
extern int void_host_lean(void);           /* core.c: parallel mode and not host-lean=0 */
enum { JOB_WAIT_DEFAULT_MS = 200 };
static uint32_t job_wait_ms;               /* ss_jobwait_dispatch; 0: the game's own 5 ms */
#endif
static __thread int machine_audio_priority;
int void_guest_one_core(void);
int void_native_worker_affinity_apply(void);
void void_machine_audio_priority(void)
{
    ss_thread_audio_nice();
    machine_audio_priority = 1;
    if (void_guest_one_core() < 0) return;
    /* Born on the one core of its guest creator; the AAudio stream it opens next must not be. The first claim of
     * the machine pins this thread to that core, and it stays there: with the mask of the other cores between
     * two blocks the game ran 1.2-1.5 times slower (a stream reopened after a pause inherits the core). */
    (void)void_native_worker_affinity_apply();
    /* On the shared core this thread must run the moment it gets the machine: at the game threads' nice it
     * stayed at ~27 % of the core and the 0.6 s ring ran dry in heavy scenes; at -19 it took up to 50 % and
     * never did (GALILEO3, 2026-12-22). */
    int rc = setpriority(PRIO_PROCESS, 0, -19), error = rc ? errno : 0;
    void_log("[one-core] FMOD producer nice -19: %s", rc ? strerror(error) : "ok");
}
static int machine_trace;
static int machine_gaps;
static int machine_signal_unlocked;
static int handoff_spin_us;
static uint64_t now_ns(void);
static uint64_t gap_handoffs, gap_wake_ns, gap_wake_max, gap_cond_returns;
static uint64_t gap_repins, gap_repin_ns, gap_migrations, gap_runnable_ns;
static __thread uint64_t gap_pending_signal;
static __thread int gap_last_cpu = -1;
static _Atomic uint32_t presenting_thread_id;
static int sleep_trace;
static int sleep_skip;
static uint64_t sleep_skipped;
static uint64_t sleep_poll_skipped;
static uint64_t sleep_sim_ticks, sleep_sim_updates;
#define SLEEP_TRACE_SITES 128
/* Only the presenting guest writes these, with the machine held. Cumulative
 * totals permit exact window differences; overflow is reported explicitly. */
static struct sleep_trace_site { uint32_t ret, parent; uint64_t n, req_ms, ns; } sleep_sites[SLEEP_TRACE_SITES];
static __thread uint32_t sleep_parent;
static uint64_t sleep_trace_overflow;
static void sleep_trace_report(uint32_t frame)
{
    if (!sleep_trace || frame % 60) return;
    unsigned order[SLEEP_TRACE_SITES], count = 0;
    for (unsigned i = 0; i < SLEEP_TRACE_SITES; ++i) if (sleep_sites[i].n) {
        unsigned j = count++;
        while (j && sleep_sites[order[j-1]].ns < sleep_sites[i].ns) { order[j] = order[j-1]; --j; }
        order[j] = i;
    }
    void_log("[sleeptrace] frame=%u main=%x cumulative=1 sites=%u overflow=%llu time_ns=%llu sim_ticks=%llu sim_updates=%llu", frame,
        t_self->id, count, (unsigned long long)sleep_trace_overflow,
        (unsigned long long)now_ns(), (unsigned long long)sleep_sim_ticks,
        (unsigned long long)sleep_sim_updates);
    for (unsigned j = 0; j < count && j < 10; ++j) {
        const struct sleep_trace_site *p = &sleep_sites[order[j]];
        void_log("[sleeptrace] ret=0x%08x n=%llu req_ms=%llu total_ms=%.6f frame=%u parent=0x%08x",
            p->ret, (unsigned long long)p->n, (unsigned long long)p->req_ms, p->ns / 1e6, frame, p->parent);
    }
}
static void machine_config(void)
{
    const char *s = getenv("SS_MACHINE_DIRECT");
    machine_direct = !s || !strcmp(s, "1");
    s = getenv("SS_WAIT_READY_INLINE");
    wait_ready_inline = s && !strcmp(s, "1");
    s = getenv("SS_JOBWAIT_NATIVE");
    jobwait_enabled = s && !strcmp(s, "1");
    s = getenv("SS_SLEEP_TRACE");
    sleep_trace = s && !strcmp(s, "1");
    if (sleep_trace) void_log("[sleeptrace] on (positive Sleep/SleepEx; nanosleep only, excludes machine reacquisition)");
    s = getenv("SS_SLEEP_SKIP");
    sleep_skip = s && !strcmp(s, "1");
    if (sleep_skip) {
        void_log("[sleepskip] on ret=0x00558a03 main-only req_ms=5 (scheduler backlog throttle -> Sleep(0))");
        void_log("[sleepskip] on ret=0x00405ceb parent=0x00558807 main-only req_ms=1 only-if-esi-ne-edi (poll already progressed -> Sleep(0))");
    }
    s = getenv("SS_FRAME_LOG");
    jobwait_diagnostics = s && !strcmp(s, "1");
    if (jobwait_enabled) void_log("[jobwait] on");
#if SS_PARALLEL_GUEST_BUILD
    s = getenv("SS_JOB_WAIT_MS");
    long job_wait = s && *s ? strtol(s, NULL, 10) : JOB_WAIT_DEFAULT_MS;
    if (void_host_lean() && job_wait > 5 && job_wait <= 1000) job_wait_ms = (uint32_t)job_wait;
    if (void_parallel_guest()) void_log("[jobwait] idle job workers wait %u ms", job_wait_ms ? job_wait_ms : 5u);
#endif
    s = getenv("SS_WAIT_DIRECT");
    wait_direct = !s || !strcmp(s, "1");
    s = getenv("SS_MACHINE_PRIORITY");
    machine_priority = s && !strcmp(s, "1");
    s = getenv("SS_MACHINE_GAPS");
    machine_gaps = s && !strcmp(s, "1");
    s = getenv("SS_MACHINE_SIGNAL_UNLOCKED");
    machine_signal_unlocked = s && !strcmp(s, "1");
    s = getenv("SS_MACHINE_TRACE");
    machine_trace = s && !strcmp(s, "1");
    s = getenv("SS_HANDOFF_SPIN");
    handoff_spin_us = s ? atoi(s) : 0;
    if (handoff_spin_us < 0) handoff_spin_us = 0;
    if (handoff_spin_us > 50) handoff_spin_us = 50; /* P5q cap: a longer spin adds wait to every handoff */
    void_log("[machine] direct FIFO handoff=%d targeted objects=%d presenter priority=%d handoff_spin_us=%d",
        machine_direct, wait_direct, machine_priority, handoff_spin_us);
}
static void machine_enqueue(int priority)
{
    if (!my_waiter) {
        /* An unlocked signal may be delayed past a spurious wake and thread
         * exit. Its node must outlive TLS; retain one node per candidate waiter. */
        my_waiter = machine_signal_unlocked ? calloc(1, sizeof *my_waiter) : &waiter_storage;
        if (!my_waiter) void_fatal("machine waiter allocation failed");
        if (machine_signal_unlocked) pthread_cond_init(&my_waiter->cond, NULL);
    }
    my_waiter->next = NULL; my_waiter->ready = 0;
    atomic_store_explicit(&my_waiter->published, 0, memory_order_relaxed);
    if (priority == 2 && machine_head) {
        /* Audio's cooperative yield must let another guest run, but returning
         * behind every waiter at every lifted back-edge starves the mixer. */
        my_waiter->next = machine_head->next;
        machine_head->next = my_waiter;
        if (machine_tail == machine_head) machine_tail = my_waiter;
        return;
    }
    if (priority && machine_head) {
        my_waiter->next = machine_head; machine_head = my_waiter; return;
    }
    if (machine_tail) machine_tail->next = my_waiter;
    else machine_head = my_waiter;
    machine_tail = my_waiter;
}
static machine_waiter *machine_pass(void)
{
    machine_waiter *next = machine_head;
    if (next) {
        machine_head = next->next;
        if (!machine_head) machine_tail = NULL;
        next->ready = 1;
        atomic_store_explicit(&next->published, 1, memory_order_release);
#if defined(__aarch64__)
        if (handoff_spin_us > 0) __asm__ volatile("sev" ::: "memory");
#endif
        if (machine_gaps) next->signaled_ns = now_ns();
        if (!machine_signal_unlocked) pthread_cond_signal(&next->cond);
    } else machine_busy = 0;
    return next;
}

/* Called under mlock, including the predicate check. Signal timestamps measure
 * the reserved-successor runnable gap, not arbitrary renderer/cap idle time. */
static void machine_wait_locked(void)
{
    while (!my_waiter->ready) {
        /* Drop the lock and poll briefly so a successor that is about to sleep can observe the
         * handoff without a futex wake. The ready flag is rechecked under mlock, so a signal that
         * lands during the spin is not lost. yield only: wfe can stall past the 50 us cap. */
        if (handoff_spin_us > 0) {
            pthread_mutex_unlock(&mlock);
            uint64_t deadline = now_ns() + (uint64_t)handoff_spin_us * 1000ull;
            int spins = 0;
            while (!atomic_load_explicit(&my_waiter->published, memory_order_acquire) && now_ns() < deadline) {
                if ((++spins & 15) == 0) {
#if defined(__aarch64__)
                    __asm__ volatile("yield" ::: "memory");
#else
                    sched_yield();
#endif
                }
            }
            pthread_mutex_lock(&mlock);
            if (my_waiter->ready) break;
        }
        pthread_cond_wait(&my_waiter->cond, &mlock);
        if (machine_gaps) ++gap_cond_returns;
    }
    if (machine_gaps && my_waiter->signaled_ns) {
        uint64_t delta = now_ns() - my_waiter->signaled_ns;
        gap_pending_signal = my_waiter->signaled_ns;
        ++gap_handoffs; gap_wake_ns += delta;
        if (delta > gap_wake_max) gap_wake_max = delta;
        my_waiter->signaled_ns = 0;
    }
}
static uint64_t ticket_next, ticket_serving;
static uint32_t next_thread_id = 0x104;
static uint32_t peb_va;
static uint8_t tls_used[TLS_SLOTS];
static pthread_mutex_t tls_lock = PTHREAD_MUTEX_INITIALIZER;

/* PE static TLS uses fs:2C; TlsAlloc uses the independent TEB+E10 slots. */
typedef struct {
    uint32_t base, raw, raw_size, total_size, alignment, callbacks;
    int attached;
} static_tls_module;
static static_tls_module static_tls_modules[STATIC_TLS_MODULES];
static uint32_t static_tls_count;
/* shortcut: mapped modules and thread storage stay resident, matching this host; add reclamation with module unloading. */

static void tls_thread_slot(void_thread *t, uint32_t index)
{
    const static_tls_module *m = &static_tls_modules[index];
    uint32_t allocation = void_galloc(m->total_size + m->alignment - 1);
    if (!allocation) void_fatal("static TLS allocation failed");
    uint32_t block = (allocation + m->alignment - 1) & ~(m->alignment - 1);
    t->tls_alloc[index] = allocation;
    memset(GPTR(block), 0, m->total_size);
    if (m->raw_size) memcpy(GPTR(block), GPTR(m->raw), m->raw_size);
    MEM32(t->static_tls + 4 * index) = block;
}

static void tls_thread_init(void_thread *t)
{
    t->static_tls = void_galloc(4 * STATIC_TLS_MODULES);
    if (!t->static_tls) void_fatal("static TLS vector allocation failed");
    MEM32(t->tib + 0x2C) = t->static_tls;
    for (uint32_t i = 0; i < static_tls_count; ++i) tls_thread_slot(t, i);
}

int void_tls_register(uint32_t base, uint32_t directory)
{
    if (!directory) return 1;
    if (!void_vm_readable(directory, 24)) return 0;
    uint32_t raw = MEM32(directory), end = MEM32(directory + 4);
    uint32_t index = MEM32(directory + 8), callbacks = MEM32(directory + 12);
    uint32_t zero_fill = MEM32(directory + 16), align_code = (MEM32(directory + 20) >> 20) & 15;
    uint64_t total = (uint64_t)end - raw + zero_fill;
    if (end < raw || total > UINT32_MAX - 8191u || align_code > 14 ||
        (end != raw && !void_vm_readable(raw, end - raw)) || !void_vm_writable(index, 4)) return 0;
    if (callbacks) {
        uint32_t n;
        for (n = 0; n < 1024; ++n) {
            uint64_t slot = (uint64_t)callbacks + 4 * n;
            if (slot + 4 > 0x100000000ull || !void_vm_readable((uint32_t)slot, 4)) return 0;
            if (!MEM32((uint32_t)slot)) break;
        }
        if (n == 1024) return 0;
    }
    pthread_mutex_lock(&threads_lock);
    for (uint32_t i = 0; i < static_tls_count; ++i) {
        if (static_tls_modules[i].base == base) { MEM32(index) = i; pthread_mutex_unlock(&threads_lock); return 1; }
    }
    if (static_tls_count == STATIC_TLS_MODULES) { pthread_mutex_unlock(&threads_lock); return 0; }
    uint32_t slot = static_tls_count++;
    static_tls_modules[slot] = (static_tls_module){ base, raw, end - raw,
        total ? (uint32_t)total : 1, align_code ? 1u << (align_code - 1) : 16, callbacks, 0 };
    MEM32(index) = slot;
    for (void_thread *t = all_threads; t; t = t->next_thread) tls_thread_slot(t, slot);
    pthread_mutex_unlock(&threads_lock);
    return 1;
}

void void_tls_callbacks(uint32_t base, uint32_t reason)
{
    for (uint32_t i = 0; i < static_tls_count; ++i) {
        static_tls_module *m = &static_tls_modules[i];
        if (m->base != base) continue;
        if (reason == 1) m->attached = 1;
        else if (reason == 0) m->attached = 0;
        uint32_t args[3] = { base, reason, 0 };
        if (m->callbacks) {
            for (uint32_t n = 0; n < 1024; ++n) {
                uint64_t slot = (uint64_t)m->callbacks + 4 * n;
                if (slot + 4 > 0x100000000ull || !void_vm_readable((uint32_t)slot, 4))
                    void_fatal("invalid static TLS callback list for %08X", base);
                uint32_t callback = MEM32((uint32_t)slot);
                if (!callback) return;
                void_call_guest(callback, 3, args, 1);
            }
            void_fatal("unterminated static TLS callback list for %08X", base);
        }
        return;
    }
}

static void tls_thread_callbacks(uint32_t reason)
{
    for (uint32_t n = 0; n < static_tls_count; ++n) {
        uint32_t i = reason == 3 ? static_tls_count - 1 - n : n;
        if (static_tls_modules[i].attached) void_tls_callbacks(static_tls_modules[i].base, reason);
    }
}

/* ---------------------------------------------------------- machine lock */
/* Time this thread spent waiting for the machine (frame statistics). */
static __thread uint64_t t_lock_wait_ns;
static __thread int t_profile = -1;   /* threads that never entered the guest; the others: void_thread.profile */
static __thread uint64_t t_hold_start, t_hold_ns, t_report_at, t_report_wait, t_entries;
static __thread uint64_t t_hold_total, t_block_start, t_block_total;
static __thread uint64_t t_event_total;
static int machine_profile_env(void)
{
    const char *s = getenv("SS_FRAME_LOG");
    int on = s && !strcmp(s, "1");
    s = getenv("SS_MACHINE_PROFILE");
    return on && !(s && !strcmp(s, "0"));
}
static __attribute__((noinline)) int machine_profile_unbound(void)
{
    if (t_profile < 0) t_profile = machine_profile_env();
    return t_profile;
}
static int machine_profile(void)
{
    void_thread *t = t_self;
    if (__builtin_expect(!t, 0)) return machine_profile_unbound();
    if (__builtin_expect(!t->profile, 0)) t->profile = 1 + machine_profile_env();
    return t->profile - 1;
}
uint64_t void_lock_wait_ns(void) { return t_lock_wait_ns; }
int void_machine_is_owned(void) { void_thread *t = t_self; return t && t->depth > 0 && t->owned; }

static uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}
#if SS_PARALLEL_GUEST_BUILD
enum { TT_WAIT_CALLS, TT_WAIT_BLOCKS, TT_WAIT_NS, TT_SLEEP_CALLS, TT_SLEEP0,
       TT_SLEEP1, TT_SLEEPN, TT_SLEEP_NS, TT_LOCK_NS, TT_LITTLE, TT_BIG, TT_PRIME, TT_SPIN_HITS };
static pthread_key_t tt_key;
static pthread_once_t tt_key_once = PTHREAD_ONCE_INIT;
static void tt_unregister(void *arg)
{
    void_thread *t = arg;
    if (!t) return;
    pthread_mutex_lock(&threads_lock);
    t->tt_live = 0;
    pthread_mutex_unlock(&threads_lock);
}
static void tt_key_init(void) { pthread_key_create(&tt_key, tt_unregister); }
static void tt_register(void_thread *t)
{
    pthread_once(&tt_key_once, tt_key_init);
    pthread_mutex_lock(&threads_lock);
    t->tt_tid = (pid_t)syscall(SYS_gettid);
    t->tt_live = pthread_getcpuclockid(pthread_self(), &t->tt_clock) == 0;
    if (t->tt_live) {
        struct timespec ts;
        if (!clock_gettime(t->tt_clock, &ts)) t->attr_cpu_previous = (uint64_t)ts.tv_sec * 1000000000ull + ts.tv_nsec;
    }
    pthread_mutex_unlock(&threads_lock);
    pthread_setspecific(tt_key, t);
}
static void tt_add(unsigned index, uint64_t value)
{
    /* Only the thread itself writes its counters: no read-modify-write needed. */
    void_thread *t = t_self;
    if (t) atomic_store_explicit(&t->tt_values[index], atomic_load_explicit(&t->tt_values[index], memory_order_relaxed) + value, memory_order_relaxed);
}
void void_thread_trace_lock_wait(uint64_t ns) { tt_add(TT_LOCK_NS, ns); }
static void tt_sample_cpu(void)
{
    int cpu = sched_getcpu();
    if (cpu >= 0 && cpu <= 7) tt_add(cpu < 4 ? TT_LITTLE : cpu < 7 ? TT_BIG : TT_PRIME, 1);
}
void void_thread_trace_dump(void)
{
    pthread_mutex_lock(&threads_lock);
    for (void_thread *t = all_threads; t; t = t->next_thread) {
        if (!t->tt_live) continue;
        struct timespec ts;
        if (clock_gettime(t->tt_clock, &ts)) continue;
        uint64_t cpu = (uint64_t)ts.tv_sec * 1000000000ull + ts.tv_nsec;
        uint64_t cpu_delta = t->tt_cpu_previous ? cpu - t->tt_cpu_previous : 0;
        t->tt_cpu_previous = cpu;
        uint64_t d[13];
        for (int i = 0; i < 13; ++i) {
            uint64_t v = atomic_load_explicit(&t->tt_values[i], memory_order_relaxed);
            d[i] = v - t->tt_previous[i]; t->tt_previous[i] = v;
        }
        char name[16] = "unknown";
        char path[80]; snprintf(path, sizeof path, "/proc/self/task/%d/comm", (int)t->tt_tid);
        FILE *f = fopen(path, "r");
        if (f) { if (fgets(name, sizeof name, f)) name[strcspn(name, "\r\n")] = 0; fclose(f); }
        void_log("[thread-trace] thread=%s tid=%d present=%d cpu_ms=%.6f wait_block_ms=%.6f wait_blocks=%.3f wait_calls=%.3f sleep_calls=%.3f sleep0=%.3f sleep1=%.3f sleepN=%.3f sleep_ms=%.6f lock_wait_ms=%.6f little=%.3f big=%.3f prime=%.3f spin_hits=%.3f",
            name, (int)t->tt_tid, t->id == atomic_load_explicit(&presenting_thread_id, memory_order_relaxed),
            cpu_delta/300e6, d[TT_WAIT_NS]/300e6, d[TT_WAIT_BLOCKS]/300.0, d[TT_WAIT_CALLS]/300.0,
            d[TT_SLEEP_CALLS]/300.0, d[TT_SLEEP0]/300.0, d[TT_SLEEP1]/300.0, d[TT_SLEEPN]/300.0,
            d[TT_SLEEP_NS]/300e6, d[TT_LOCK_NS]/300e6, d[TT_LITTLE]/300.0, d[TT_BIG]/300.0, d[TT_PRIME]/300.0, d[TT_SPIN_HITS]/300.0);
    }
    pthread_mutex_unlock(&threads_lock);
}
#endif

/* Diagnostic only, serialized by ownership of the guest machine. Frame rows
 * cover [previous frame marker, current marker). Wait is charged on acquire;
 * hold is split at frame markers, including the presenting thread's open hold.
 * This measures wall occupancy (including preemption), not sampled CPU time. */
#define MACHINE_TRACE_THREADS 256
static struct machine_trace_row {
    uint32_t id, start;
    int linux_tid;
    char name[16];
    uint64_t hold, wait, longest, entries;
} machine_rows[MACHINE_TRACE_THREADS];
static unsigned machine_row_count;
static __thread struct machine_trace_row *t_trace_row;
static __thread uint64_t t_trace_start, t_trace_wait;
static FILE *machine_trace_file;
static FILE *machine_holds_file;
static uint64_t machine_trace_previous;

static void machine_trace_begin(void)
{
    if (!machine_trace) return;
    if (!t_trace_row && machine_row_count < MACHINE_TRACE_THREADS) {
        t_trace_row = &machine_rows[machine_row_count++];
        t_trace_row->id = t_self->id; t_trace_row->start = t_self->start;
        t_trace_row->linux_tid = gettid();
        pthread_getname_np(pthread_self(), t_trace_row->name, sizeof t_trace_row->name);
    }
    t_trace_start = now_ns();
    if (t_trace_row) {
        t_trace_row->wait += t_lock_wait_ns - t_trace_wait;
        ++t_trace_row->entries;
    }
    t_trace_wait = t_lock_wait_ns;
}

static void machine_trace_end(void)
{
    if (!machine_trace || !t_trace_row) return;
    uint64_t span = now_ns() - t_trace_start;
    t_trace_row->hold += span;
    if (span > t_trace_row->longest) t_trace_row->longest = span;
    if (machine_holds_file)
        fprintf(machine_holds_file, "%llu,%llu,%x\n", (unsigned long long)t_trace_start,
            (unsigned long long)(t_trace_start+span), t_trace_row->id);
}

static void machine_trace_frame(uint32_t frame, uint64_t cpu, uint64_t render_wait)
{
    if (!machine_trace) return;
    uint64_t now = now_ns();
    static uint64_t previous_cpu, previous_render;
    uint64_t cpu_delta = cpu - previous_cpu, render_delta = render_wait - previous_render;
    previous_cpu = cpu; previous_render = render_wait;
    machine_trace_end();
    t_trace_start = now_ns();
    if (!machine_trace_file) {
        char path[1200];
        snprintf(path, sizeof path, "%s/p5k-machine.csv", void_data_dir());
        machine_trace_file = fopen(path, "w");
        if (machine_trace_file) {
            setvbuf(machine_trace_file, NULL, _IOFBF, 256 * 1024);
            fprintf(machine_trace_file, "frame,time_ns,span_ns,guest_tid,start,linux_tid,name,hold_ns,wait_ns,longest_ns,entries,main_cpu_ns,render_wait_ns\n");
        }
        snprintf(path, sizeof path, "%s/p5k-machine-holds.csv", void_data_dir());
        machine_holds_file = fopen(path, "w");
        if (machine_holds_file) {
            setvbuf(machine_holds_file, NULL, _IOFBF, 256 * 1024);
            fputs("start_ns,end_ns,guest_tid\n", machine_holds_file);
        }
    }
    for (unsigned i = 0; i < machine_row_count; ++i) {
        struct machine_trace_row *r = &machine_rows[i];
        if (machine_trace_file && machine_trace_previous)
            fprintf(machine_trace_file, "%u,%llu,%llu,%x,%08x,%d,%s,%llu,%llu,%llu,%llu,%llu,%llu\n",
                frame, (unsigned long long)now, (unsigned long long)(now-machine_trace_previous),
                r->id, r->start, r->linux_tid, r->name,
                (unsigned long long)r->hold, (unsigned long long)r->wait,
                (unsigned long long)r->longest, (unsigned long long)r->entries,
                (unsigned long long)cpu_delta, (unsigned long long)render_delta);
        r->hold = r->wait = r->longest = r->entries = 0;
    }
    if (machine_trace_file && frame % 120 == 0) fflush(machine_trace_file);
    if (machine_holds_file && frame % 120 == 0) fflush(machine_holds_file);
    machine_trace_previous = now;
}

static void pin_guest_thread(void);

static void machine_hold_begin(void)
{
    if (machine_gaps) {
        int cpu = sched_getcpu();
        pthread_mutex_lock(&mlock);
        if (gap_pending_signal) {
            gap_runnable_ns += now_ns() - gap_pending_signal; gap_pending_signal = 0;
        }
        if (gap_last_cpu >= 0 && cpu != gap_last_cpu) ++gap_migrations;
        pthread_mutex_unlock(&mlock);
        gap_last_cpu = cpu;
    }
    machine_trace_begin();
    if (machine_profile()) { t_hold_start = now_ns(); ++t_entries; }
}

static void machine_hold_end(void)
{
    machine_trace_end();
    if (!machine_profile()) return;
    uint64_t now = now_ns();
    t_hold_ns += now - t_hold_start;
    t_hold_total += now - t_hold_start;
    if (!t_report_at) t_report_at = now;
    if (now - t_report_at >= 1000000000ull) {
        double sec = (now - t_report_at) / 1e9;
        void_log("[machine] tid=%x start=%08x span=%.3fs hold=%.3fms/s lock_wait=%.3fms/s handoffs=%.1f/s",
            t_self->id, t_self->start, sec, t_hold_ns / 1e6 / sec,
            (t_lock_wait_ns - t_report_wait) / 1e6 / sec, t_entries / sec);
        t_report_at = now; t_report_wait = t_lock_wait_ns; t_hold_ns = t_entries = 0;
    }
}

/* Called on the presenting guest thread. Hold includes nonblocking host work;
 * blocked excludes machine reacquisition and includes events/render waits. */
void void_machine_frame(uint32_t frame, uint64_t cpu, uint64_t render_wait)
{
    if (jobwait_enabled && jobwait_diagnostics && frame % 60 == 0)
        void_log("[jobwait] frame=%u hits=%llu falls=%llu", frame,
            (unsigned long long)jobwait_hits, (unsigned long long)jobwait_falls);
    atomic_store_explicit(&presenting_thread_id, t_self->id, memory_order_relaxed);
    sleep_trace_report(frame);
    if (sleep_skip && jobwait_diagnostics && frame % 60 == 0) {
        void_log("[sleepskip] frame=%u ret=0x00558a03 n=%llu", frame, (unsigned long long)sleep_skipped);
        void_log("[sleepskip] frame=%u ret=0x00405ceb parent=0x00558807 n=%llu", frame, (unsigned long long)sleep_poll_skipped);
    }
    if (machine_gaps) {
        static FILE *file;
        if (!file) {
            char path[1200];
            snprintf(path, sizeof path, "%s/p5l-gaps.csv", void_data_dir());
            file = fopen(path, "w");
            if (file) fputs("frame,time_ns,handoffs,wake_ns,wake_max_ns,cond_returns,repins,repin_ns,migrations,runnable_gap_ns\n", file);
        }
        pthread_mutex_lock(&mlock);
        if (file) fprintf(file, "%u,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu\n", frame,
            (unsigned long long)now_ns(), (unsigned long long)gap_handoffs,
            (unsigned long long)gap_wake_ns, (unsigned long long)gap_wake_max,
            (unsigned long long)gap_cond_returns, (unsigned long long)gap_repins,
            (unsigned long long)gap_repin_ns, (unsigned long long)gap_migrations,
            (unsigned long long)gap_runnable_ns);
        gap_handoffs = gap_wake_ns = gap_wake_max = gap_cond_returns = 0;
        gap_repins = gap_repin_ns = gap_migrations = gap_runnable_ns = 0;
        pthread_mutex_unlock(&mlock);
        if (file && frame % 120 == 0) fflush(file);
    }
    machine_trace_frame(frame, cpu, render_wait);
    if (!machine_profile()) return;
    static __thread uint64_t last_hold, last_wait, last_block, last_event;
    static __thread uint64_t last_cpu, last_render;
    uint64_t hold = t_hold_total + now_ns() - t_hold_start;
    if (last_hold) void_log("[machine-frame] frame=%u tid=%x hold=%.3f lock=%.3f blocked=%.3f event=%.3f cpu=%.3f render_wait=%.3f ms",
        frame, t_self->id, (hold - last_hold) / 1e6,
        (t_lock_wait_ns - last_wait) / 1e6, (t_block_total - last_block) / 1e6,
        (t_event_total - last_event) / 1e6, (cpu - last_cpu) / 1e6,
        (render_wait - last_render) / 1e6);
    last_hold = hold; last_wait = t_lock_wait_ns; last_block = t_block_total;
    last_event = t_event_total;
    last_cpu = cpu; last_render = render_wait;
}

/* Where the machine changes hands: blocking host calls by their return
 * address, machine entries and yields. Atomic counters, reported with the
 * frame statistics (void_handoff_report) as offsets into this library. */
#define HANDOFF_SITES 32
static _Atomic uintptr_t handoff_pc[HANDOFF_SITES];
static _Atomic uint64_t handoff_count[HANDOFF_SITES];
static _Atomic uint64_t handoff_acquires, handoff_yields, handoff_sched_yields;

static void handoff_note(uintptr_t pc)
{
    unsigned h = (unsigned)(pc >> 2) & (HANDOFF_SITES - 1u);
    for (unsigned i = 0; i < HANDOFF_SITES; ++i, h = (h + 1u) & (HANDOFF_SITES - 1u)) {
        uintptr_t seen = atomic_load_explicit(&handoff_pc[h], memory_order_relaxed);
        if (!seen) {
            uintptr_t expected = 0;
            if (!atomic_compare_exchange_strong(&handoff_pc[h], &expected, pc) && expected != pc) continue;
            seen = pc;
        }
        if (seen == pc) { atomic_fetch_add_explicit(&handoff_count[h], 1, memory_order_relaxed); return; }
    }
}

void void_handoff_report(char *out, size_t cap, uint32_t frames)
{
    Dl_info info;
    uintptr_t base = dladdr((void *)&void_handoff_report, &info) && info.dli_fbase ? (uintptr_t)info.dli_fbase : 0;
    double per = frames ? (double)frames : 1.0;
    int used = snprintf(out, cap, "machine acquires %.1f, yields %.1f, sched_yield %.1f per frame; blocking sites",
        (double)atomic_exchange(&handoff_acquires, 0) / per, (double)atomic_exchange(&handoff_yields, 0) / per,
        (double)atomic_exchange(&handoff_sched_yields, 0) / per);
    for (unsigned i = 0; i < HANDOFF_SITES && used > 0 && (size_t)used < cap - 40; ++i) {
        uint64_t n = atomic_exchange(&handoff_count[i], 0);
        uintptr_t pc = atomic_load_explicit(&handoff_pc[i], memory_order_relaxed);
        if (n) used += snprintf(out + used, cap - (size_t)used, " +%lx:%.1f", (unsigned long)(pc - base), (double)n / per);
    }
    if (void_parallel_guest() && used > 0 && (size_t)used < cap - 64) {
        extern void void_host_lock_report(uint64_t *, uint64_t *);
        uint64_t contended, wait_ns;
        void_host_lock_report(&contended, &wait_ns);
        snprintf(out + used, cap - (size_t)used, "; host lock contended %.1f wait %.2f ms per frame",
            (double)contended / per, (double)wait_ns / 1e6 / per);
    }
}

/* A cheap clock for the re-pin interval: the virtual counter the vDSO's
 * clock_gettime reads anyway, without its conversion. */
static inline uint64_t counter_ticks(void)
{
    uint64_t ticks;
    __asm__ volatile("mrs %0, cntvct_el0" : "=r"(ticks));
    return ticks;
}

static inline uint64_t counter_frequency(void)
{
    uint64_t freq;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(freq));
    return freq ? freq : 1;
}

/* Android may reset affinity when the app changes lifecycle state. The
 * re-pin is a system call, and the machine changes hands at every blocking
 * host call and contended yield: a quarter of a second between them is soon
 * enough after a lifecycle change and keeps the call out of the frame. */
static void repin_if_due(void)
{
    if (ss_affinity_enabled() && (ss_affinity_enabled() != 4 && ss_affinity_enabled() != 5)) return; /* policies 1-3 apply at role registration only */
    static __thread uint64_t pinned_at;
    uint64_t now = counter_ticks();
    if (!pinned_at || now - pinned_at >= counter_frequency() / 4u) {
        pinned_at = now;
        uint64_t begin = machine_gaps ? now_ns() : 0;
        pin_guest_thread();
        if (machine_gaps) {
            pthread_mutex_lock(&mlock);
            ++gap_repins; gap_repin_ns += now_ns() - begin;
            pthread_mutex_unlock(&mlock);
        }
    }
}

#if SS_PARALLEL_GUEST_BUILD
extern void *void_trace_acquired(const char *, uint64_t, int);
extern void void_trace_held(void *, uint64_t);
extern const char *void_trace_site(const char *);
static __thread void *trace_machine_row;
static __thread uint64_t trace_machine_start;
#endif
static void machine_acquire(void)
{
#if SS_PARALLEL_GUEST_BUILD
    uint64_t trace_begin = now_ns(), trace_old_wait = t_lock_wait_ns;
#endif
    pthread_once(&machine_config_once, machine_config);
    pthread_mutex_lock(&mlock);
    uint64_t ticket = ticket_next++;
    if (machine_direct) {
        if (machine_busy) {
            uint64_t start = now_ns();
            machine_enqueue(machine_audio_priority || (machine_priority && t_self->id == atomic_load_explicit(&presenting_thread_id, memory_order_relaxed)));
            machine_wait_locked();
            t_lock_wait_ns += now_ns() - start;
        } else machine_busy = 1;
    } else if (ticket != ticket_serving) {
        uint64_t start = now_ns();
        while (ticket != ticket_serving) pthread_cond_wait(&mcond, &mlock);
        t_lock_wait_ns += now_ns() - start;
    }
    pthread_mutex_unlock(&mlock);
#if SS_PARALLEL_GUEST_BUILD
    uint64_t trace_end = now_ns();
    trace_machine_row = void_trace_acquired("machine_acquire", trace_end-trace_begin, t_lock_wait_ns != trace_old_wait);
    trace_machine_start = trace_end;
    tt_add(TT_LOCK_NS, t_lock_wait_ns - trace_old_wait);
#endif
    t_self->owned = 1;
    atomic_fetch_add_explicit(&handoff_acquires, 1, memory_order_relaxed);
    repin_if_due();
    machine_hold_begin();
}

static void machine_release(void)
{
#if SS_PARALLEL_GUEST_BUILD
    void_trace_held(trace_machine_row, now_ns()-trace_machine_start);
    trace_machine_row = NULL;
#endif
    machine_hold_end();
    t_self->owned = 0;
    pthread_mutex_lock(&mlock);
    ++ticket_serving;
    machine_waiter *successor = NULL;
    if (machine_direct) successor = machine_pass();
    else pthread_cond_broadcast(&mcond);
    pthread_mutex_unlock(&mlock);
    if (machine_signal_unlocked && successor) pthread_cond_signal(&successor->cond);
}

static int machine_contended(void)
{
    /* Racy read is fine: a missed waiter is picked up at the next edge. */
    return __atomic_load_n(&ticket_next, __ATOMIC_RELAXED) - __atomic_load_n(&ticket_serving, __ATOMIC_RELAXED) > 1;
}

static uint32_t make_peb(void)
{
    if (peb_va) return peb_va;
    peb_va = void_galloc(0x1000);
    MEM8(peb_va + 2) = 0;                          /* BeingDebugged */
    MEM32(peb_va + 8) = void_module_exe_base();    /* ImageBaseAddress */
    MEM32(peb_va + 0x18) = void_process_heap();    /* ProcessHeap */
    MEM32(peb_va + 0x64) = void_guest_cpu_count();  /* NumberOfProcessors */
    MEM32(peb_va + 0xA4) = 6;                      /* OSMajorVersion */
    MEM32(peb_va + 0xA8) = 2;                      /* OSMinorVersion */
    MEM16(peb_va + 0xAC) = 9200;                   /* OSBuildNumber */
    MEM32(peb_va + 0xB0) = 2;                      /* OSPlatformId: VER_PLATFORM_WIN32_NT */
    return peb_va;
}

static void_thread *thread_new(uint32_t guest_stack)
{
    void_thread *t = (void_thread *)calloc(1, sizeof *t);
    if (!t) void_fatal("thread allocation failed");
    void_cpu_init(&t->cpu);
    if (!guest_stack) guest_stack = GUEST_STACK_DEFAULT;
    guest_stack = (guest_stack + 0xFFFFu) & ~0xFFFFu;
    extern uint32_t void_vm_origin(uint32_t origin);
    uint32_t origin = void_vm_origin(0x5354414Bu);   /* 'STAK' */
    uint32_t lo = void_vm_alloc(0, guest_stack, 0x3000u, 0x04u);
    void_vm_origin(0x54494220u);                      /* 'TIB ' */
    uint32_t tib = void_vm_alloc(0, 0x1000, 0x3000u, 0x04u);
    void_vm_origin(origin);
    if (!lo || !tib) void_fatal("guest stack/TIB allocation failed");
    pthread_mutex_lock(&mlock);
    t->id = next_thread_id;
    next_thread_id += 4;
    pthread_mutex_unlock(&mlock);
    t->stack_lo = lo;
    t->stack_hi = lo + guest_stack;
    t->tib = tib;
    MEM32(tib + 0x00) = 0xFFFFFFFFu;        /* ExceptionList: end of chain */
    MEM32(tib + 0x04) = t->stack_hi;        /* StackBase */
    MEM32(tib + 0x08) = t->stack_lo;        /* StackLimit */
    MEM32(tib + 0x18) = tib;                /* Self */
    MEM32(tib + 0x20) = 0x100;              /* ClientId.UniqueProcess */
    MEM32(tib + 0x24) = t->id;              /* ClientId.UniqueThread */
    MEM32(tib + 0x30) = make_peb();         /* ProcessEnvironmentBlock */
    /* The bridge-style headroom native32 kept above the first frame. */
    t->regs.esp = t->stack_hi - 0x100;
    t->regs.fs = tib;
    t->regs.fpu_cw = 0x027F;
    t->regs.fpu_tw = 0xFFFF;
    t->regs.fpu_top_bias = 0;
    t->regs.fp_round_mask = t->regs.fp_store_mask = ~0ull;   /* fp_cw_masks(0x027F) */
    t->regs.fpu_cmp = 1;
    t->regs.mxcsr = 0x1F80;
    pthread_mutex_lock(&threads_lock);
    pthread_once(&cpu_model_once, cpu_model_init);
    t->affinity_mask = guest_process_mask;
    select_virtual_cpu(t);
    tls_thread_init(t);
    t->next_thread = all_threads;
    all_threads = t;
    pthread_mutex_unlock(&threads_lock);
    return t;
}

/* TlsAlloc and TlsFree zero the slot in every thread, as Windows does: a
 * module that frees its index and one that allocates it next must not see a
 * stale value (the MSVC CRT keeps a function pointer in its slot). */
static void tls_clear_everywhere(uint32_t index)
{
    pthread_mutex_lock(&threads_lock);
    for (void_thread *t = all_threads; t; t = t->next_thread) {
        t->tls[index] = 0;
        if (index < 64) MEM32(t->tib + 0xE10 + 4 * index) = 0;
    }
    pthread_mutex_unlock(&threads_lock);
}

/* A host thread entering the guest for the first time (the launcher
 * thread, a timer or audio callback) becomes a guest thread. */
static __attribute__((noinline)) void_thread *thread_adopt(void)
{
    void_thread *t = t_self_tls = thread_new(GUEST_STACK_DEFAULT);
    t->object = void_object_new(VOID_OBJ_THREAD, 0);
    t->object->data = t;
    t->pt = pthread_self();
#if SS_PARALLEL_GUEST_BUILD
    tt_register(t);
#endif
    pin_guest_thread();
    return t;
}
void_thread *void_thread_self(void)
{
    void_thread *t = t_self;
    return __builtin_expect(t != NULL, 1) ? t : thread_adopt();
}

/* Points void_cpu() of the calling host thread at its own register file. */
static void void_cpu_bind(void_thread *t)
{
#if defined(VOID_CPU_GLOBAL)
    (void)t;
#elif defined(__aarch64__)
    void **tls;
    __asm__ volatile("mrs %0, tpidr_el0" : "=r"(tls));
    void *cur = tls[void_cpu_tls_offset / sizeof(void *)];
    if (cur == (void *)&t->cpu) return;
    if (cur) void_fatal("[cpu-tls] TLS byte offset %llu of thread %x already holds %p", (unsigned long long)void_cpu_tls_offset, t->id, cur);
#if SS_PARALLEL_GUEST_BUILD
    void_host_state_bind(&t->host_state);
#endif
    tls[void_cpu_tls_offset / sizeof(void *)] = &t->cpu;
    __asm__ volatile("" ::: "memory");
#else
    void_cpu_tls = &t->cpu;
#endif
}

#if SS_PARALLEL_GUEST_BUILD
static int place_apply(void);
static int place_due(void);
#endif

static void void_cpu_unbind(void)
{
#if defined(VOID_CPU_GLOBAL)
#elif defined(__aarch64__)
    void **tls;
    __asm__ volatile("mrs %0, tpidr_el0" : "=r"(tls));
#if SS_PARALLEL_GUEST_BUILD
    if (tls[void_cpu_tls_offset / sizeof(void *)]) void_host_state_unbind((char *)tls[void_cpu_tls_offset / sizeof(void *)] + sizeof(struct recomp_cpu));
#endif
    tls[void_cpu_tls_offset / sizeof(void *)] = NULL;
    __asm__ volatile("" ::: "memory");
#else
    void_cpu_tls = NULL;
#endif
}

/* parallel-guest (P3 slice C): no machine lock. A guest thread (its start routine, or the game's main entry)
 * only binds its per-thread register file; a host thread that enters to run guest code (input, audio,
 * settings) also takes the recursive host lock at depth 0, as it used to be serialized by the machine lock.
 * Blocking calls drop the host lock entirely and restore its depth afterwards. */

#if SS_PARALLEL_GUEST_BUILD
/* Android can enter host services before void_files_init sets the data root.
 * Apply the override on the first guest entry after that root is available. */
static pthread_once_t cpu_override_once = PTHREAD_ONCE_INIT;
static void cpu_override_init(void)
{
    char path[1200], buf[64], *end;
    snprintf(path, sizeof path, "%s/guest-cpus", void_data_dir());
    FILE *f = fopen(path, "r");
    if (!f) return;
    if (fgets(buf, sizeof buf, f)) {
        errno = 0;
        long count = strtol(buf, &end, 10);
        int valid = end != buf;
        while (*end == ' ' || *end == '\t' || *end == '\r' || *end == '\n') ++end;
        if (valid && !errno && !*end && count >= 1 && count <= 16) {
            pthread_once(&cpu_model_once, cpu_model_init);
            pthread_mutex_lock(&threads_lock);
            guest_cpu_count = (uint32_t)count;
            guest_system_mask = guest_process_mask = (uint32_t)((1ull << count) - 1);
            if (peb_va) MEM32(peb_va + 0x64) = guest_cpu_count;
            for (void_thread *t = all_threads; t; t = t->next_thread) {
                t->affinity_mask &= guest_process_mask;
                if (!t->affinity_mask) t->affinity_mask = guest_process_mask;
                select_virtual_cpu(t);
            }
            pthread_mutex_unlock(&threads_lock);
            void_log("[void] guest cpu count %ld (override)", count);
        }
    }
    fclose(f);
}
#endif
#if SS_PARALLEL_GUEST_BUILD
static int wake_one_enabled(void);
#endif
static void machine_enter_common(int guest_entry)
{
#if SS_PARALLEL_GUEST_BUILD
    if (*void_data_dir() && wake_one_enabled()) pthread_once(&machine_config_once, machine_config);
    if (*void_data_dir()) pthread_once(&cpu_override_once, cpu_override_init);
#endif
    void_thread *t = void_thread_self();
#if SS_PARALLEL_GUEST_BUILD
    if (machine_audio_priority && void_parallel_guest()) {
        static __thread uint64_t fmod_pinned_at;
        uint64_t now = counter_ticks();
        if (!fmod_pinned_at || now - fmod_pinned_at >= counter_frequency() / 4u) {
            extern void void_fmod_affinity_apply(void);
            fmod_pinned_at = now;
            void_fmod_affinity_apply();
        }
    }
#endif
    if (t->depth++ == 0) {
        void_cpu_bind(t);
        if (void_parallel_guest()) {
            if (!guest_entry) { void_host_lock(); t->enter_host_locked = 1; }
            t->owned = 1;
        } else {
            handoff_note((uintptr_t)__builtin_return_address(0));
            machine_acquire();
        }
        select_virtual_cpu(t);
        void_regs_load(&t->regs);
    }
}

void void_machine_enter(void) { machine_enter_common(0); }
void void_machine_enter_guest(void) { machine_enter_common(1); }

uint32_t void_guest_cpu_id(void)
{
    void_thread *thread = void_thread_self();
    select_virtual_cpu(thread);
    return thread->virtual_cpu;
}

void void_machine_leave(void)
{
    void_thread *t = t_self;
    if (!t || t->depth <= 0) void_fatal("machine leave without a claim");
    if (--t->depth == 0) {
        void_regs_save(&t->regs);
        if (void_parallel_guest()) {
            t->owned = 0;
            if (t->enter_host_locked) { t->enter_host_locked = 0; void_host_unlock(); }
        } else machine_release();
    }
}

void void_blocking_begin(void)
{
    handoff_note((uintptr_t)__builtin_return_address(0));
    void_thread *t = t_self;
    if (!t || t->depth <= 0) void_fatal("blocking call outside the guest machine");
    void_regs_save(&t->regs);
    /* Timestamp before release: on the single guest core the awakened owner
     * can preempt this pthread before machine_release returns. */
    if (machine_profile()) t_block_start = now_ns();
    if (void_parallel_guest()) {
        t->owned = 0;
        t->blocked_depth = void_host_release_all();
        return;
    }
    machine_release();
}

void void_blocking_end(void)
{
    void_thread *t = t_self;
    if (machine_profile()) t_block_total += now_ns() - t_block_start;
    if (void_parallel_guest()) {
        void_host_restore(t->blocked_depth);
        t->blocked_depth = 0;
        t->owned = 1;
#if SS_PARALLEL_GUEST_BUILD
        if (place_due()) place_apply();
#endif
    } else machine_acquire();
    void_regs_load(&t->regs);
}

static void yield_hook(void)
{
    if (!machine_contended()) return;
    void_thread *t = t_self;
    if (!t || t->depth <= 0) void_fatal("yield outside the guest machine");
    void_regs_save(&t->regs);
    atomic_fetch_add_explicit(&handoff_yields, 1, memory_order_relaxed);
    machine_hold_end();
    pthread_mutex_lock(&mlock);
    /* Reserve our return before another thread can run. Releasing first lets
     * the next owner mistake a preempted yielding thread for no contender. */
    uint64_t ticket = ticket_next++;
    uint64_t start = now_ns();
    t->owned = 0;
    ++ticket_serving;
    if (machine_direct) {
        /* Audio returns after one other guest; ordinary/presenter yields
         * remain FIFO. Never reselect audio itself ahead of the current head. */
        machine_enqueue(machine_audio_priority ? 2 : 0);
        machine_waiter *successor = machine_pass();
        if (machine_signal_unlocked && successor) {
            pthread_mutex_unlock(&mlock);
            pthread_cond_signal(&successor->cond);
            pthread_mutex_lock(&mlock);
        }
        machine_wait_locked();
    } else {
        pthread_cond_broadcast(&mcond);
        while (ticket != ticket_serving) pthread_cond_wait(&mcond, &mlock);
    }
    t->owned = 1;
    t_lock_wait_ns += now_ns() - start;
#if SS_PARALLEL_GUEST_BUILD
    tt_add(TT_LOCK_NS, now_ns() - start);
#endif
    pthread_mutex_unlock(&mlock);
    repin_if_due();
    machine_hold_begin();
    void_regs_load(&t->regs);
}

uint32_t void_thread_id(void) { return void_thread_self()->id; }
uint32_t void_get_last_error(void) { return void_thread_self()->last_error; }
void void_set_last_error(uint32_t e) { void_thread *t = void_thread_self(); t->last_error = e; MEM32(t->tib + 0x34) = e; }

/* ---------------------------------------------------- guest call helpers */
uint32_t void_call_guest(uint32_t va, int nargs, const uint32_t *args, int stdcall_pops)
{
    recomp_func_t fn = void_resolve(va);
    uint32_t entry_esp = g_esp, caller = g_cur_func;
    uint32_t ebx = g_ebx, esi = g_esi, edi = g_edi, ebp = g_ebp;
    for (int i = nargs; i > 0; --i) PUSH32(g_esp, args[i - 1]);
    PUSH32(g_esp, RECOMP_RETADDR);
    /* parallel-guest invariant: lifted code always runs at host-lock depth 0 (a callback from a thunk
     * releases the host lock, as the old machine lock let other guests run at the callback's backedges). */
    uint32_t host_held = void_parallel_guest() ? void_host_release_all() : 0;
    fn();
    if (host_held) void_host_restore(host_held);
    uint32_t expected = stdcall_pops ? entry_esp : entry_esp - 4u * (uint32_t)nargs;
    /* A thread root has no guest caller; old FMOD workers return with plain RET. */
    int thread_cdecl = stdcall_pops == 2 && nargs == 1 && g_esp == entry_esp - 4u;
    if (g_esp != expected && !thread_cdecl) {
        void_log("[void] guest call %08X: ESP %08X, expected %08X (args %d, %s)", va, g_esp, expected, nargs,
            stdcall_pops ? "stdcall" : "cdecl");
        void_lift_trap(va, "guest callback stack imbalance");
    }
    g_esp = entry_esp;
    g_ebx = ebx; g_esi = esi; g_edi = edi; g_ebp = ebp;
    g_cur_func = caller;
    return g_eax;
}

uint32_t void_call_guest_this(uint32_t va, uint32_t this_ptr, int nargs, const uint32_t *args)
{
    g_ecx = this_ptr;
    return void_call_guest(va, nargs, args, 1);
}

/* --------------------------------------------------------------- handles */
#define MAX_HANDLES 65536
static void_object *handles[MAX_HANDLES];
static uint32_t handle_access[MAX_HANDLES]; /* Named event opens may restrict rights. */
static pthread_mutex_t handle_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t wait_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t wait_cond = PTHREAD_COND_INITIALIZER;
static uint32_t handle_hint;
/* Looking a handle up takes no lock: entries are single words, and the object itself was never protected by it (the lock
 * was released before the first use). Writers hold handle_lock and end with this barrier, so a thread that learns of a
 * new, closed or restricted handle through guest memory finds the table already changed: entry store, dmb, store of
 * the handle on this side; load of the handle, address dependency, load of the entry on the other. */
#define HANDLE_PUBLISH() __atomic_thread_fence(__ATOMIC_SEQ_CST)

#if SS_PARALLEL_GUEST_BUILD
/* Behind every event, mutex, semaphore and thread object (all are created here, with extra == 0); wait_lock held. */
typedef struct {
    int signaller;   /* wait-attr: thread id of the last signal */
    int parked;      /* entries of object_waiters that name this object: 0 = a signal has nobody to wake */
    void_object *next_closed;
    uint64_t closed_ns;
} object_private;
static inline int object_kind_private(int kind)
{
    return kind == VOID_OBJ_EVENT || kind == VOID_OBJ_MUTEX || kind == VOID_OBJ_SEMAPHORE || kind == VOID_OBJ_THREAD;
}
static void objects_park(int count, void_object **objects, int add)
{
    for (int i = 0; i < count; ++i) if (object_kind_private(objects[i]->kind)) ((object_private *)(objects[i] + 1))->parked += add;
}
#endif

#if SS_PARALLEL_GUEST_BUILD
/* A wait or a signal looks its handle up without a lock and without a reference. When another thread closes the last
 * handle in that moment, the object must stay what it is until the first thread is through, so its memory is given back
 * one second later at the earliest (by a later close). One on which a thread waits even then (undefined in Windows) is
 * never freed: that thread still changes `parked` when it leaves. */
static void object_bury(void_object *o)
{
    static void_object *first, **last = &first;
    void_object *dead = NULL;
    uint64_t now = now_ns();
    pthread_mutex_lock(&wait_lock);
    object_private *p = (object_private *)(o + 1);
    p->next_closed = NULL;
    p->closed_ns = now;
    *last = o;
    last = &p->next_closed;
    while (first != o && now - (p = (object_private *)(first + 1))->closed_ns > 1000000000ull) {
        void_object *old = first;
        first = p->next_closed;
        if (p->parked) continue;
        p->next_closed = dead;
        dead = old;
    }
    pthread_mutex_unlock(&wait_lock);
    while (dead) { void_object *old = dead; dead = ((object_private *)(old + 1))->next_closed; free(old); }
}
#endif

void_object *void_object_new(int kind, size_t extra)
{
#if SS_PARALLEL_GUEST_BUILD
    /* All waitable objects created here use extra == 0; reserve private provenance. */
    size_t diagnostic = object_kind_private(kind) && !extra ? sizeof(object_private) : 0;
    void_object *o = (void_object *)calloc(1, sizeof *o + extra + diagnostic);
#else
    void_object *o = (void_object *)calloc(1, sizeof *o + extra);
#endif
    if (!o) void_fatal("object allocation failed");
    o->kind = kind;
    o->refs = 1;
    if (extra) o->data = (void *)(o + 1);
    return o;
}

void void_object_release(void_object *o)
{
    if (!o) return;
    pthread_mutex_lock(&handle_lock);
    int last = --o->refs == 0;
    pthread_mutex_unlock(&handle_lock);
    if (last) {
        if (o->destroy) o->destroy(o);
#if SS_PARALLEL_GUEST_BUILD
        if (object_kind_private(o->kind)) { object_bury(o); return; }
#endif
        free(o);
    }
}

uint32_t void_handle_new(void_object *o)
{
    pthread_mutex_lock(&handle_lock);
    for (uint32_t n = 0; n < MAX_HANDLES; ++n) {
        uint32_t i = (handle_hint + n) % MAX_HANDLES;
        if (!i) continue;
        if (!handles[i]) {
            handle_access[i] = UINT32_MAX;
            __atomic_store_n(&handles[i], o, __ATOMIC_RELEASE);
            handle_hint = i + 1;
            pthread_mutex_unlock(&handle_lock);
            HANDLE_PUBLISH();
            return 0x1000u + 4u * i;
        }
    }
    pthread_mutex_unlock(&handle_lock);
    void_fatal("handle table full");
}

static uint32_t handle_index(uint32_t h)
{
    if (h < 0x1000u || (h & 3u)) return 0;
    uint32_t i = (h - 0x1000u) / 4u;
    return i < MAX_HANDLES ? i : 0;
}

void_object *void_handle_get(uint32_t h, int kind)
{
    if (h == 0xFFFFFFFEu) {           /* GetCurrentThread pseudo-handle */
        void_object *o = void_thread_self()->object;
        return (kind == VOID_OBJ_NONE || kind == VOID_OBJ_THREAD) ? o : NULL;
    }
    void_object *o = __atomic_load_n(&handles[handle_index(h)], __ATOMIC_ACQUIRE);   /* entry 0 is never used: NULL */
    if (o && kind != VOID_OBJ_NONE && o->kind != kind) return NULL;
    return o;
}

int void_handle_close(uint32_t h)
{
    uint32_t i = handle_index(h);
    pthread_mutex_lock(&handle_lock);
    void_object *o = i ? handles[i] : NULL;
    if (o) __atomic_store_n(&handles[i], NULL, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&handle_lock);
    HANDLE_PUBLISH();
    if (!o) return 0;
    void_object_release(o);
    return 1;
}

uint32_t void_handle_dup(uint32_t h)
{
    void_object *o = void_handle_get(h, VOID_OBJ_NONE);
    if (!o) return 0;
    pthread_mutex_lock(&handle_lock);
    ++o->refs;
    pthread_mutex_unlock(&handle_lock);
    uint32_t duplicate = void_handle_new(o);
    pthread_mutex_lock(&handle_lock);
    handle_access[handle_index(duplicate)] = handle_access[handle_index(h)];
    pthread_mutex_unlock(&handle_lock);
    HANDLE_PUBLISH();
    return duplicate;
}

static int event_handle_allows(uint32_t handle, uint32_t access)
{
    uint32_t index = handle_index(handle);
    return index && __atomic_load_n(&handles[index], __ATOMIC_ACQUIRE) &&
        (__atomic_load_n(&handle_access[index], __ATOMIC_RELAXED) & access) == access;
}

/* ---------------------------------------------------------------- waiting */
typedef struct object_waiter {
    void_object **objects;
    int count;
    pthread_cond_t *cond;
    struct object_waiter *next;
#if SS_PARALLEL_GUEST_BUILD
    int wait_all, leaving;
    void_object *pending;
#endif
} object_waiter;
static object_waiter *object_waiters;
#if SS_PARALLEL_GUEST_BUILD
static _Atomic uint64_t wait_signal_sequence;
static pthread_once_t wake_one_once = PTHREAD_ONCE_INIT;
static int wake_one;
static _Atomic int wake_one_known = -1;   /* wake_one_enabled()'s answer once it is final */
static _Atomic uint64_t wake_notifies, wake_signaled, wake_skipped, wake_renotify;
static void wake_one_init(void)
{
    char path[1024], buf[32];
    snprintf(path, sizeof path, "%s/wake-one", void_data_dir());
    FILE *f = fopen(path, "r");
    wake_one = 1;
    if (f) { if (fgets(buf, sizeof buf, f)) { char *end; long value = strtol(buf, &end, 10); if (end != buf && value == 0) wake_one = 0; } fclose(f); }
    if (wake_one) void_log("[void] wake-one on");
}
static int wake_one_enabled(void)
{
    int known = atomic_load_explicit(&wake_one_known, memory_order_acquire);
    if (__builtin_expect(known >= 0, 1)) return known;
    if (void_parallel_guest()) pthread_once(&wake_one_once, wake_one_init);
    atomic_store_explicit(&wake_one_known, wake_one, memory_order_release);   /* 0 without the parallel mode */
    return wake_one;
}
void void_wake_one_dump(void)
{
    if (!wake_one_enabled()) return;
    void_log("[wake-one] notifies=%llu signaled=%llu skipped=%llu renotify=%llu",
        (unsigned long long)atomic_exchange(&wake_notifies, 0),
        (unsigned long long)atomic_exchange(&wake_signaled, 0),
        (unsigned long long)atomic_exchange(&wake_skipped, 0),
        (unsigned long long)atomic_exchange(&wake_renotify, 0));
}
static _Atomic int wait_lean_on = -1;     /* wait_lean() */
static pthread_once_t wait_spin_once = PTHREAD_ONCE_INIT;
static unsigned wait_spin_us;
static void wait_spin_init(void)
{
    char path[1024], buf[32], *end;
    snprintf(path, sizeof path, "%s/wait-spin-us", void_data_dir());
    FILE *f = fopen(path, "r");
    if (!f) return;
    if (fgets(buf, sizeof buf, f)) {
        errno = 0;
        unsigned long value = strtoul(buf, &end, 10);
        while (*end == ' ' || *end == '\t' || *end == '\r' || *end == '\n') ++end;
        if (!errno && end != buf && !*end && value <= 1000 && buf[0] != '-') wait_spin_us = (unsigned)value;
    }
    fclose(f);
}
#endif

#if SS_PARALLEL_GUEST_BUILD
extern int wait_attr_enabled;
extern __thread void *wait_caller;
/* Caller holds wait_lock. The bounded table aggregates each thread and object. */
static void attr_record(uintptr_t object, int kind, int manual, int signaller, uint64_t ns)
{
    if (!wait_attr_enabled || !void_parallel_guest() || !t_self) return;
    uintptr_t caller = (uintptr_t)wait_caller;
    wait_attr_row *row = NULL;
    for (unsigned i = 0; i < 64; ++i) {
        wait_attr_row *r = &t_self->attr_rows[i];
        if (r->blocks && r->object == object && r->kind == kind) { row = r; break; }
        if (!r->blocks && !row) row = r;
    }
    if (!row) { ++t_self->attr_dropped; return; }
    if (!row->blocks) { row->object = object; row->kind = kind; row->manual = manual; }
    if (!row->blocks || row->caller != caller) {
        Dl_info info;
        row->caller = caller; row->offset = caller;
        if (caller && dladdr((void *)caller, &info) && info.dli_fbase) row->offset -= (uintptr_t)info.dli_fbase;
    }
    ++row->blocks; row->ns += ns; row->signaller = signaller;
}
static void attr_thread_name(int tid, char name[16])
{
    char path[80];
    snprintf(name, 16, "%d", tid);
    snprintf(path, sizeof path, "/proc/self/task/%d/comm", tid);
    FILE *f = fopen(path, "r");
    if (f) { if (fgets(name, 16, f)) name[strcspn(name, "\r\n")] = 0; fclose(f); }
}
void void_wait_attr_tick(uint64_t now)
{
    static uint64_t last;
    static unsigned frames;
    ++frames;
    if (!last) { last = now; frames = 0; return; }
    if (now - last < 5000000000ull) return;
    unsigned nframes = frames ? frames : 1;
    frames = 0; last = now;
    pthread_mutex_lock(&threads_lock);
    pthread_mutex_lock(&wait_lock);
    for (void_thread *t = all_threads; t; t = t->next_thread) {
        if (!t->tt_live) continue;
        struct timespec ts;
        if (clock_gettime(t->tt_clock, &ts)) continue;
        uint64_t cpu = (uint64_t)ts.tv_sec * 1000000000ull + ts.tv_nsec;
        uint64_t delta = t->attr_cpu_previous ? cpu - t->attr_cpu_previous : 0;
        t->attr_cpu_previous = cpu;
        int order[5] = {-1,-1,-1,-1,-1};
        for (int i = 0; i < 64; ++i) {
            wait_attr_row *r = &t->attr_rows[i];
            if (!r->blocks) continue;
            for (int j = 0; j < 5; ++j) if (order[j] < 0 || r->ns > t->attr_rows[order[j]].ns) {
                for (int k = 4; k > j; --k) order[k] = order[k-1];
                order[j] = i; break;
            }
        }
        if (delta >= (uint64_t)nframes * 2000000ull) {
            char thread[16]; attr_thread_name(t->tt_tid, thread);
            for (int j = 0; j < 5 && order[j] >= 0; ++j) {
                wait_attr_row *r = &t->attr_rows[order[j]];
                const char *kind = r->kind == -1 ? "CS" : r->kind == -2 ? "sleep" : r->kind == VOID_OBJ_EVENT ? (r->manual ? "event-manual" : "event-auto") : r->kind == VOID_OBJ_SEMAPHORE ? "semaphore" : r->kind == VOID_OBJ_MUTEX ? "mutex" : r->kind == VOID_OBJ_THREAD ? "thread" : "other";
                char signaller[16]; attr_thread_name(r->signaller, signaller);
                void_log("[wait-attr] thr=%s obj=%p kind=%s blocks=%.3f block_ms=%.6f signaller=%s caller=0x%lx", thread, (void *)r->object, kind, r->blocks/(double)nframes, r->ns/(nframes*1e6), signaller, (unsigned long)r->offset);
            }
        }
        if (t->attr_dropped) { char thread[16]; attr_thread_name(t->tt_tid, thread); void_log("[wait-attr] thr=%s dropped=%llu", thread, (unsigned long long)t->attr_dropped); t->attr_dropped = 0; }
        memset(t->attr_rows, 0, sizeof t->attr_rows);
    }
    pthread_mutex_unlock(&wait_lock);
    pthread_mutex_unlock(&threads_lock);
}
#endif

/* wait_lock held. Only waiters for the changed object need to recheck.
 * A NULL object is the explicit global/queued-input wake path. */
static void wait_notify(void_object *object)
{
#if SS_PARALLEL_GUEST_BUILD
    /* wait_lock makes this the only writer; the readers spin without the lock. */
    atomic_store_explicit(&wait_signal_sequence, atomic_load_explicit(&wait_signal_sequence, memory_order_relaxed) + 1, memory_order_relaxed);
    /* Registering, the last look at the object and going to sleep happen under one hold of wait_lock, and so do the change
     * of the object and this call: nobody registered for the object means nobody sleeps on it. */
    if (object && atomic_load_explicit(&wait_lean_on, memory_order_relaxed) > 0 && object_kind_private(object->kind) &&
        !((object_private *)(object + 1))->parked) return;
#endif
    if (!wait_direct) { pthread_cond_broadcast(&wait_cond); return; }
#if SS_PARALLEL_GUEST_BUILD
    if (wait_direct && wake_one_enabled() && object &&
        (object->kind == VOID_OBJ_SEMAPHORE ||
         (object->kind == VOID_OBJ_EVENT && !object->manual_reset))) {
        int budget = object->kind == VOID_OBJ_SEMAPHORE ? object->count : !!object->signaled;
        atomic_fetch_add(&wake_notifies, 1);
        for (object_waiter *w = object_waiters; w; w = w->next)
            if (!w->leaving && w->pending == object && budget > 0) --budget;
        for (object_waiter *w = object_waiters; w; w = w->next) {
            int match = 0;
            for (int i = 0; i < w->count; ++i) if (w->objects[i] == object) { match = 1; break; }
            if (!match || w->leaving) continue;
            if (w->wait_all) { pthread_cond_signal(w->cond); continue; }
            if (budget > 0 && !w->pending) {
                w->pending = object; --budget;
                pthread_cond_signal(w->cond);
                atomic_fetch_add(&wake_signaled, 1);
            } else atomic_fetch_add(&wake_skipped, 1);
        }
        return;
    }
#endif
    for (object_waiter *w = object_waiters; w; w = w->next) {
        int match = object == NULL;
        for (int i = 0; !match && i < w->count; ++i) match = w->objects[i] == object;
        if (match) pthread_cond_signal(w->cond);
    }
}
/* Diagnostic signal provenance, accessed only under wait_lock. Collisions
 * replace entries; matching object identity is checked before use. */
typedef struct { void_object *object; uint32_t tid, caller; } signal_info;
typedef struct { uintptr_t pc[12]; unsigned count; } profile_stack;
static _Unwind_Reason_Code profile_unwind(struct _Unwind_Context *context, void *arg)
{
    profile_stack *stack = arg;
    if (stack->count == 12) return _URC_END_OF_STACK;
    stack->pc[stack->count++] = _Unwind_GetIP(context);
    return _URC_NO_REASON;
}
static void profile_trace(const char *action, uintptr_t object)
{
    profile_stack stack = {0};
    Dl_info info;
    uintptr_t base = dladdr((void *)&profile_trace, &info) && info.dli_fbase ? (uintptr_t)info.dli_fbase : 0;
    _Unwind_Backtrace(profile_unwind, &stack);
    char line[320]; int used = snprintf(line, sizeof line, "[wait-stack] %s tid=%x object=%lx", action, t_self ? t_self->id : 0, (unsigned long)object);
    for (unsigned i = 0; i < stack.count && used > 0 && (size_t)used < sizeof line - 24; ++i) {
        Dl_info owner;
        if (!dladdr((void *)stack.pc[i], &owner) || (uintptr_t)owner.dli_fbase != base) break;
        used += snprintf(line + used, sizeof line - used, " +%lx", (unsigned long)(stack.pc[i] - base));
    }
    void_log("%s", line);
}
static signal_info signal_sites[256];
static void signal_note(void_object *o)
{
#if SS_PARALLEL_GUEST_BUILD
    extern int wait_attr_enabled;
    if (wait_attr_enabled && void_parallel_guest() && (o->kind == VOID_OBJ_EVENT || o->kind == VOID_OBJ_MUTEX || o->kind == VOID_OBJ_SEMAPHORE || o->kind == VOID_OBJ_THREAD))
        *(int *)(o + 1) = (int)syscall(SYS_gettid);
#endif
    if (!machine_profile()) return;
    signal_info *s = &signal_sites[((uintptr_t)o >> 4) & 255];
    static __thread uint64_t traced_at;
    uint64_t now = now_ns();
    if (now - traced_at >= 1000000000ull) { profile_trace("signal", (uintptr_t)o); traced_at = now; }
    void_thread *t = t_self;
    *s = (signal_info){o, t ? t->id : 0, t && t->owned ? MEM32(g_esp) : 0};
}
typedef struct {
    uint32_t handle, caller, signal_tid, signal_caller;
    uint64_t count, event_ns, lock_ns, max_ns, polls, timeouts;
    int kind;
    uintptr_t object;
} wait_stat;
static __thread wait_stat wait_stats[64];
static __thread uint64_t wait_report_at;
static void wait_note(uint32_t handle, uint32_t caller, uint64_t event_ns,
    uint64_t lock_ns, signal_info signal, uint32_t timeout, uint32_t result, void_object *object)
{
    unsigned slot = (handle >> 2) & 63;
    for (unsigned i = 0; i < 64; ++i) {
        unsigned at = (slot + i) & 63;
        if (!wait_stats[at].count || wait_stats[at].handle == handle) { slot = at; break; }
    }
    wait_stat *s = &wait_stats[slot];
    s->handle = handle; s->caller = caller; ++s->count;
    s->kind = object ? object->kind : 0;
    s->object = (uintptr_t)object;
    s->polls += timeout == 0; s->timeouts += result == WAIT_TIMEOUT_;
    s->event_ns += event_ns; s->lock_ns += lock_ns;
    if (event_ns > s->max_ns) s->max_ns = event_ns;
    s->signal_tid = signal.tid; s->signal_caller = signal.caller;
    uint64_t now = now_ns();
    if (!wait_report_at) wait_report_at = now;
    if (now - wait_report_at < 1000000000ull) return;
    for (unsigned i = 0; i < 64; ++i) {
        s = &wait_stats[i];
        if (s->count) void_log("[wait] tid=%x handle=%08x caller=%08x n=%llu event=%.3fms lock=%.3fms max=%.3fms signal_tid=%x signal_caller=%08x kind=%d polls=%llu timeouts=%llu object=%lx",
            t_self->id, s->handle, s->caller, (unsigned long long)s->count,
            s->event_ns / 1e6, s->lock_ns / 1e6, s->max_ns / 1e6, s->signal_tid, s->signal_caller,
            s->kind, (unsigned long long)s->polls, (unsigned long long)s->timeouts, (unsigned long)s->object);
    }
    profile_trace("wait", (uintptr_t)object);
    memset(wait_stats, 0, sizeof wait_stats); wait_report_at = now;
}
#include "wait_ready.h"

void void_object_signal(void_object *o)
{
    pthread_mutex_lock(&wait_lock);
    signal_note(o);
    o->signaled = 1;
    wait_notify(o);
    pthread_mutex_unlock(&wait_lock);
}

void void_wait_broadcast(void)
{
    pthread_mutex_lock(&wait_lock);
    if (wait_direct) wait_notify(NULL);
    pthread_cond_broadcast(&wait_cond);
    pthread_mutex_unlock(&wait_lock);
}

#if SS_PARALLEL_GUEST_BUILD
typedef struct { _Atomic uint64_t key, calls, polls, blocks, ns; } wait_trace_row;
static wait_trace_row wait_trace[4096];
static _Atomic uint64_t wait_trace_dropped;
static void wait_trace_note(uint32_t caller, unsigned kind, int poll, int blocked, uint64_t ns) {
    uint64_t key = ((uint64_t)caller << 8) | (kind + 1u);
    for (unsigned i=0;i<32;i++) {
        wait_trace_row *r=&wait_trace[((caller * 2654435761u) + kind + i)&4095];
        uint64_t old=0;
        if (atomic_compare_exchange_strong_explicit(&r->key,&old,key,memory_order_relaxed,memory_order_relaxed) || old==key) {
            atomic_fetch_add_explicit(&r->calls,1,memory_order_relaxed);
            atomic_fetch_add_explicit(&r->polls,poll,memory_order_relaxed);
            atomic_fetch_add_explicit(&r->blocks,blocked,memory_order_relaxed);
            atomic_fetch_add_explicit(&r->ns,ns,memory_order_relaxed); return;
        }
    }
    atomic_fetch_add_explicit(&wait_trace_dropped, 1, memory_order_relaxed);
}
void void_wait_trace_dump(void) {
    typedef struct { uint64_t key,c,p,b,n; } snap;
    snap top[15]={{0}};
    for (unsigned i=0;i<4096;i++) {
        wait_trace_row *r=&wait_trace[i]; uint64_t key=atomic_load_explicit(&r->key,memory_order_relaxed);
        if (!key) continue;
        snap x={key,atomic_exchange_explicit(&r->calls,0,memory_order_relaxed),atomic_exchange_explicit(&r->polls,0,memory_order_relaxed),atomic_exchange_explicit(&r->blocks,0,memory_order_relaxed),atomic_exchange_explicit(&r->ns,0,memory_order_relaxed)};
        if (!x.c) continue;
        for (int j=0;j<15;j++) if (!top[j].key || x.n>top[j].n) { for(int k=14;k>j;k--) top[k]=top[k-1]; top[j]=x; break; }
    }
    uint64_t dropped=atomic_exchange_explicit(&wait_trace_dropped,0,memory_order_relaxed);
    if (dropped) void_log("[wait-trace] dropped=%llu",(unsigned long long)dropped);
    for (int j=0;j<15 && top[j].key;j++) {
        unsigned kind=(unsigned)(top[j].key&255)-1;
        const char *name=kind==VOID_OBJ_EVENT?"event":kind==VOID_OBJ_SEMAPHORE?"semaphore":kind==VOID_OBJ_MUTEX?"mutex":kind==VOID_OBJ_THREAD?"thread":"other";
        void_log("[wait-trace] caller=%08x kind=%s calls=%.3f polls=%.3f blocks=%.3f blocked_ms=%.6f",(unsigned)(top[j].key>>8),name,top[j].c/300.0,top[j].p/300.0,top[j].b/300.0,top[j].n/300e6);
    }
}
#endif

/* Optional extra wake condition (MsgWaitForMultipleObjects: queued input). */
typedef int (*void_wait_extra)(void *);

#if SS_PARALLEL_GUEST_BUILD
/* 1: waits and Sleep use the short paths below: parallel mode, targeted wake-ups (wait-direct, wake-one), no spinning.
 * Final once the data folder is known; until then the old path runs, and both kinds of waiters can share the list. */
static __attribute__((noinline)) int wait_lean_init(void)
{
    if (!*void_data_dir()) return 0;
    int on = void_host_lean() && wake_one_enabled();
    if (on) {   /* in this order: without wake-one the parallel mode never reads the machine options */
        pthread_once(&machine_config_once, machine_config);
        pthread_once(&wait_spin_once, wait_spin_init);
        on = wait_direct && !wait_spin_us && !jobwait_enabled && !wait_ready_inline;
    }
    atomic_store_explicit(&wait_lean_on, on, memory_order_release);
    return on;
}
static inline int wait_lean(void)
{
    int on = atomic_load_explicit(&wait_lean_on, memory_order_acquire);
    return __builtin_expect(on >= 0, 1) ? on : wait_lean_init();
}

/* void_blocking_begin/end for a wait of the parallel mode that runs no guest code: the registers live in the thread's
 * own CPU struct, nobody touches them meanwhile, so they need no copy. */
static inline __attribute__((always_inline)) void park_begin(void_thread *t)
{
    if (!t || t->depth <= 0) void_fatal("blocking call outside the guest machine");
    handoff_note((uintptr_t)__builtin_return_address(0));
    t->owned = 0;
    t->blocked_depth = void_host_release_all();
}
static inline __attribute__((always_inline)) void park_end(void_thread *t)
{
    if (t->blocked_depth) { void_host_restore(t->blocked_depth); t->blocked_depth = 0; }
    t->owned = 1;
    if (place_due()) place_apply();
}

/* wait_core for the parallel mode. A ready wait (4 of 5) takes and frees wait_lock once and leaves the host lock and the
 * registers alone. A wait that has to sleep registers under the same hold of wait_lock in which it saw the objects not
 * ready, and gives the lock up only inside pthread_cond_wait. Whoever makes an object ready does so and signals under
 * wait_lock: either before that look (which then sees it) or after the registration (which it then finds). */
static void wait_lean_trace(unsigned kind, int poll, int blocked, uint64_t ns)
{
    wait_trace_note(MEM32(g_esp), kind, poll, blocked, ns);
}
static uint32_t wait_core_lean(int count, void_object **objects, int wait_all, uint32_t timeout)
{
    void_thread *self = void_thread_self();
    uint32_t tid = self->id, result = WAIT_TIMEOUT_;
    if (__builtin_expect(wait_attr_enabled, 0)) tt_sample_cpu();
    tt_add(TT_WAIT_CALLS, 1);
    pthread_mutex_lock(&wait_lock);
    if (wait_try_ready(count, objects, wait_all, tid, &result) || !timeout) {
        unsigned kind = objects[0]->kind;   /* once the lock is free, another thread may close and free the object */
        pthread_mutex_unlock(&wait_lock);
        if (__builtin_expect(wait_attr_enabled, 0)) wait_lean_trace(kind, !timeout, 0, 0);
        return result;
    }
    object_waiter waiter = { .objects = objects, .count = count, .cond = &self->wait_cond, .wait_all = wait_all };
    object_waiter **link = &object_waiters;
    while (*link) link = &(*link)->next;
    *link = &waiter;
    objects_park(count, objects, 1);
    park_begin(self);   /* only gives the host lock up, which never waits: the order host lock, wait_lock stays */
    struct timespec deadline;
    if (timeout != INFINITE_) {
        clock_gettime(CLOCK_REALTIME, &deadline);
        deadline.tv_sec += timeout / 1000u;
        deadline.tv_nsec += (long)(timeout % 1000u) * 1000000L;
        if (deadline.tv_nsec >= 1000000000L) { deadline.tv_sec++; deadline.tv_nsec -= 1000000000L; }
    }
    uint64_t begin = now_ns();
    for (;;) {
        tt_add(TT_WAIT_BLOCKS, 1);
        int rc = timeout == INFINITE_ ? pthread_cond_wait(&self->wait_cond, &wait_lock)
                                      : pthread_cond_timedwait(&self->wait_cond, &wait_lock, &deadline);
        waiter.pending = NULL;
        /* Also after a timeout: a signal may have raced it. */
        if (wait_try_ready(count, objects, wait_all, tid, &result) || rc == ETIMEDOUT) break;
    }
    for (link = &object_waiters; *link != &waiter; link = &(*link)->next) {}
    *link = waiter.next;
    objects_park(count, objects, -1);
    /* A wake-up spent on this thread that it did not use goes on to the next waiter. */
    for (int i = 0; i < count; ++i) {
        void_object *o = objects[i];
        if ((o->kind == VOID_OBJ_SEMAPHORE && o->count > 0) || (o->kind == VOID_OBJ_EVENT && !o->manual_reset && o->signaled)) {
            atomic_fetch_add_explicit(&wake_renotify, 1, memory_order_relaxed);
            wait_notify(o);
        }
    }
    uint64_t ns = now_ns() - begin;
    unsigned kind = objects[0]->kind;
    if (__builtin_expect(wait_attr_enabled, 0)) {
        void_object *o = wait_all && count > 1 ? NULL : (result < (uint32_t)count ? objects[result] : (count == 1 ? objects[0] : NULL));
        attr_record((uintptr_t)o, o ? o->kind : VOID_OBJ_NONE, o && o->kind == VOID_OBJ_EVENT && o->manual_reset,
            result < (uint32_t)count && o && object_kind_private(o->kind) ? ((object_private *)(o + 1))->signaller : 0, ns);
    }
    pthread_mutex_unlock(&wait_lock);
    tt_add(TT_WAIT_NS, ns);
    park_end(self);
    if (__builtin_expect(wait_attr_enabled, 0)) wait_lean_trace(kind, 0, 1, ns);
    return result;
}
#endif

/* Out of line: it fetches the addresses of its TLS variables at the start, the short path has none. */
static __attribute__((noinline)) uint32_t wait_core(int count, void_object **objects, int wait_all, uint32_t timeout,
    void_wait_extra extra, void *extra_arg, uint32_t first_handle)
{
#if SS_PARALLEL_GUEST_BUILD
    uint32_t trace_caller = MEM32(g_esp);
    unsigned trace_kind = count && objects[0] ? objects[0]->kind : VOID_OBJ_NONE;
    uint64_t trace_block_ns = 0;
    int trace_blocked = 0;
    if (wait_attr_enabled) tt_sample_cpu();   /* a system call */
    tt_add(TT_WAIT_CALLS, 1);
#endif
    int profile = machine_profile();
    uint64_t begin = profile ? now_ns() : 0;
    uint64_t lock_before = profile ? t_lock_wait_ns : 0;
    uint32_t caller = profile ? MEM32(g_esp) : 0;
    uint32_t requested_timeout = timeout;
    void_thread *self = void_thread_self();
    uint32_t tid = self->id;
    struct timespec deadline;
    if (timeout != INFINITE_) {
        clock_gettime(CLOCK_REALTIME, &deadline);
        deadline.tv_sec += timeout / 1000u;
        deadline.tv_nsec += (long)(timeout % 1000u) * 1000000L;
        if (deadline.tv_nsec >= 1000000000L) { deadline.tv_sec++; deadline.tv_nsec -= 1000000000L; }
    }
    int blocking = timeout != 0;
    int dropped = 0;
    object_waiter waiter = {objects, count, &self->wait_cond, NULL};
#if SS_PARALLEL_GUEST_BUILD
    waiter.wait_all = wait_all; waiter.leaving = 0; waiter.pending = NULL;
#endif
    int registered = 0;
    uint32_t result = WAIT_TIMEOUT_;
    if (blocking && (wait_ready_inline || jobwait_active)) {
        pthread_mutex_lock(&wait_lock);
        if (wait_try_ready(count, objects, wait_all, tid, &result)) goto wait_done;
        pthread_mutex_unlock(&wait_lock);
    }
    if (blocking) { void_blocking_begin(); dropped = 1; }
    pthread_mutex_lock(&wait_lock);
    for (;;) {
        if (wait_try_ready(count, objects, wait_all, tid, &result)) break;
        if (extra && extra(extra_arg)) { result = WAIT_OBJECT_0_ + (uint32_t)count; break; }
        if (!timeout) break;
        if (wait_direct && !registered) {
#if SS_PARALLEL_GUEST_BUILD
            if (wake_one_enabled()) {
                object_waiter **tail = &object_waiters;
                while (*tail) tail = &(*tail)->next;
                *tail = &waiter; registered = 1;
            } else {
#endif
            waiter.next = object_waiters; object_waiters = &waiter; registered = 1;
#if SS_PARALLEL_GUEST_BUILD
            }
            objects_park(count, objects, 1);
#endif
        }
        pthread_cond_t *cond = wait_direct ? &self->wait_cond : &wait_cond;
#if SS_PARALLEL_GUEST_BUILD
        pthread_once(&wait_spin_once, wait_spin_init);
        if (wait_spin_us && void_parallel_guest()) {
            uint64_t sequence = atomic_load_explicit(&wait_signal_sequence, memory_order_relaxed);
            uint64_t until = now_ns() + (uint64_t)wait_spin_us * 1000u;
            pthread_mutex_unlock(&wait_lock);
            for (unsigned iterations = 0; ; ++iterations) {
                if (atomic_load_explicit(&wait_signal_sequence, memory_order_relaxed) != sequence) break;
                if (!(iterations & 63u) && now_ns() >= until) break;
                __asm__ __volatile__("yield");
            }
            pthread_mutex_lock(&wait_lock);
            waiter.pending = NULL; /* A signal during the unlocked spin was not queued on the condition. */
            if (wait_try_ready(count, objects, wait_all, tid, &result)) { tt_add(TT_SPIN_HITS, 1); break; }
            if (extra && extra(extra_arg)) { tt_add(TT_SPIN_HITS, 1); result = WAIT_OBJECT_0_ + (uint32_t)count; break; }
        }
#endif
#if SS_PARALLEL_GUEST_BUILD
        uint64_t trace_before = now_ns();
        trace_blocked = 1;
        tt_add(TT_WAIT_BLOCKS, 1);
#endif
        int rc = timeout == INFINITE_ ? pthread_cond_wait(cond, &wait_lock)
                                      : pthread_cond_timedwait(cond, &wait_lock, &deadline);
#if SS_PARALLEL_GUEST_BUILD
        trace_block_ns += now_ns() - trace_before;
        tt_add(TT_WAIT_NS, now_ns() - trace_before);
#endif
#if SS_PARALLEL_GUEST_BUILD
        waiter.pending = NULL;
#endif
        if (rc == ETIMEDOUT) {
            result = WAIT_TIMEOUT_;
            /* One last check: a signal may have raced the timeout. */
            timeout = 0;
        }
    }
wait_done:;
    signal_info signal = {0};
    if (registered) {
#if SS_PARALLEL_GUEST_BUILD
        if (wake_one_enabled()) {
            waiter.leaving = 1;
            waiter.pending = NULL;
            for (int i = 0; i < count; ++i) {
                void_object *o = objects[i];
                if ((o->kind == VOID_OBJ_SEMAPHORE && o->count > 0) ||
                    (o->kind == VOID_OBJ_EVENT && !o->manual_reset && o->signaled)) {
                    atomic_fetch_add(&wake_renotify, 1);
                    wait_notify(o);
                }
            }
        }
#endif
        object_waiter **link = &object_waiters;
        while (*link != &waiter) link = &(*link)->next;
        *link = waiter.next;
#if SS_PARALLEL_GUEST_BUILD
        objects_park(count, objects, -1);
#endif
    }
    if (profile && count) {
        unsigned hit = result < (uint32_t)count ? result : 0;
        signal_info *s = &signal_sites[((uintptr_t)objects[hit] >> 4) & 255];
        if (s->object == objects[hit]) signal = *s;
    }
#if SS_PARALLEL_GUEST_BUILD
    if (wait_attr_enabled && trace_blocked && void_parallel_guest()) {
        void_object *o = wait_all && count > 1 ? NULL : (result < (uint32_t)count ? objects[result] : (count == 1 ? objects[0] : NULL));
        int signaller = result < (uint32_t)count && o && (o->kind == VOID_OBJ_EVENT || o->kind == VOID_OBJ_MUTEX || o->kind == VOID_OBJ_SEMAPHORE || o->kind == VOID_OBJ_THREAD) ? *(int *)(o + 1) : 0;
        attr_record((uintptr_t)o, o ? o->kind : VOID_OBJ_NONE, o && o->kind == VOID_OBJ_EVENT && o->manual_reset, signaller, trace_block_ns);
    }
#endif
    pthread_mutex_unlock(&wait_lock);
    uint64_t event_end = profile ? now_ns() : 0;
    if (dropped) void_blocking_end();
    if (profile) {
        if (dropped) t_event_total += event_end - t_block_start;
        wait_note(first_handle, caller, event_end - begin,
            t_lock_wait_ns - lock_before, signal, requested_timeout, result, count ? objects[0] : NULL);
    }
#if SS_PARALLEL_GUEST_BUILD
    if (wait_attr_enabled) wait_trace_note(trace_caller, trace_kind, requested_timeout == 0, trace_blocked, trace_block_ns);
#endif
    return result;
}

uint32_t void_wait(int count, const uint32_t *hs, int wait_all, uint32_t timeout)
{
    void_object *objects[64];
    if (count <= 0 || count > 64) { void_set_last_error(ERROR_INVALID_PARAMETER_); return WAIT_FAILED_; }
    for (int i = 0; i < count; ++i) {
        objects[i] = void_handle_get(hs[i], VOID_OBJ_NONE);
        if (!objects[i]) {
            void_log("[void] wait on invalid handle %08X (caller %08X)", hs[i], g_cur_func);
            void_set_last_error(ERROR_INVALID_HANDLE_);
            return WAIT_FAILED_;
        }
        if (objects[i]->kind == VOID_OBJ_EVENT && !event_handle_allows(hs[i], 0x100000u)) {
            void_set_last_error(ERROR_ACCESS_DENIED_); return WAIT_FAILED_;
        }
    }
#if SS_PARALLEL_GUEST_BUILD
    if (wait_lean() && !machine_profile()) return wait_core_lean(count, objects, wait_all, timeout);
#endif
    return wait_core(count, objects, wait_all, timeout, NULL, NULL, hs[0]);
}

uint32_t void_wait_extra_cond(int count, const uint32_t *hs, uint32_t timeout, int (*extra)(void *), void *arg)
{
    void_object *objects[64];
    if (count < 0 || count > 63) { void_set_last_error(ERROR_INVALID_PARAMETER_); return WAIT_FAILED_; }
    for (int i = 0; i < count; ++i) {
        objects[i] = void_handle_get(hs[i], VOID_OBJ_NONE);
        if (!objects[i]) { void_set_last_error(ERROR_INVALID_HANDLE_); return WAIT_FAILED_; }
        if (objects[i]->kind == VOID_OBJ_EVENT && !event_handle_allows(hs[i], 0x100000u)) {
            void_set_last_error(ERROR_ACCESS_DENIED_); return WAIT_FAILED_;
        }
    }
    return wait_core(count, objects, 0, timeout, extra, arg, count ? hs[0] : 0);
}

/* ------------------------------------------------------------- kernel32 */
#define K32 "kernel32.dll"

WINAPI_EXPORT(K32, GetLastError, 0) { return void_get_last_error(); }
WINAPI_EXPORT(K32, SetLastError, 1) { void_set_last_error(ARG(0)); return 0; }
WINAPI_EXPORT(K32, GetCurrentThreadId, 0) { return void_thread_id(); }
WINAPI_EXPORT(K32, GetCurrentThread, 0) { return 0xFFFFFFFEu; }
WINAPI_EXPORT(K32, GetCurrentProcess, 0) { return 0xFFFFFFFFu; }
WINAPI_EXPORT(K32, GetCurrentProcessId, 0) { return 0x100u; }
WINAPI_EXPORT(K32, GetThreadTimes, 5)
{
    uint64_t created = void_now_100ns();
    for (int i = 0; i < 4; ++i) {
        uint64_t value = i == 0 ? created : 0;
        MEM32(ARG(i + 1)) = (uint32_t)value;
        MEM32(ARG(i + 1) + 4) = (uint32_t)(value >> 32);
    }
    return 1;
}

WINAPI_EXPORT(K32, TlsAlloc, 0)
{
    pthread_mutex_lock(&tls_lock);
    for (uint32_t i = 0; i < TLS_SLOTS; ++i) {
        if (!tls_used[i]) {
            tls_used[i] = 1;
            pthread_mutex_unlock(&tls_lock);
            tls_clear_everywhere(i);
            return i;
        }
    }
    pthread_mutex_unlock(&tls_lock);
    return 0xFFFFFFFFu;              /* TLS_OUT_OF_INDEXES */
}

WINAPI_EXPORT(K32, TlsFree, 1)
{
    uint32_t i = ARG(0);
    if (i >= TLS_SLOTS || !tls_used[i]) { void_set_last_error(ERROR_INVALID_PARAMETER_); return 0; }
    tls_clear_everywhere(i);
    tls_used[i] = 0;
    return 1;
}

WINAPI_EXPORT(K32, TlsGetValue, 1)
{
    uint32_t i = ARG(0);
    if (i >= TLS_SLOTS) { void_set_last_error(ERROR_INVALID_PARAMETER_); return 0; }
    void_thread *t = self_guest();
    t->last_error = 0; MEM32(t->tib + 0x34) = 0;   /* void_set_last_error(0) */
    return t->tls[i];
}

WINAPI_EXPORT(K32, TlsSetValue, 2)
{
    uint32_t i = ARG(0);
    if (i >= TLS_SLOTS) { void_set_last_error(ERROR_INVALID_PARAMETER_); return 0; }
    void_thread *t = self_guest();
    t->tls[i] = ARG(1);
    if (i < 64) MEM32(t->tib + 0xE10 + 4 * i) = ARG(1);
    return 1;
}

WINAPI_EXPORT(K32, FlsAlloc, 1) { return TlsAlloc_impl(); }
WINAPI_EXPORT(K32, FlsFree, 1) { return TlsFree_impl(); }
WINAPI_EXPORT(K32, FlsGetValue, 1) { return TlsGetValue_impl(); }
WINAPI_EXPORT(K32, FlsSetValue, 2) { return TlsSetValue_impl(); }

/* Critical sections live in guest memory; contention waits on a generation
 * counter so an unlock between the owner check and the wait is never lost.
 * cs_waiters counts threads parked on it: a waiter registers while it still
 * holds the machine and only then lets it go, and a release runs on the
 * machine too, so a release that sees no waiters skips the wake-up (the
 * game's CRT takes a few thousand uncontended sections a frame). */
static pthread_mutex_t cs_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cs_cond = PTHREAD_COND_INITIALIZER;
static uint64_t cs_generation;
static uint32_t cs_waiters;
#if SS_PARALLEL_GUEST_BUILD
static struct { uint32_t cs; int tid; uint64_t generation; } cs_signallers[256];
#endif

static uint32_t cs_effective_spin(uint32_t spin)
{
    return sysconf(_SC_NPROCESSORS_CONF) > 1 ? spin : 0;
}

static void cs_init(uint32_t cs, uint32_t spin)
{
    MEM32(cs + 0) = 0xFFFFFFFFu;     /* DebugInfo: none, as Windows 8+ leaves it */
    MEM32(cs + 4) = 0xFFFFFFFFu;     /* LockCount: free */
    MEM32(cs + 8) = 0;               /* RecursionCount */
    MEM32(cs + 12) = 0;              /* OwningThread */
    MEM32(cs + 16) = 0;              /* LockSemaphore */
    MEM32(cs + 20) = cs_effective_spin(spin); /* SpinCount */
}

WINAPI_EXPORT(K32, InitializeCriticalSection, 1) { cs_init(ARG(0), 0); return 0; }
WINAPI_EXPORT(K32, InitializeCriticalSectionAndSpinCount, 2) { cs_init(ARG(0), ARG(1)); return 1; }
WINAPI_EXPORT(K32, InitializeCriticalSectionEx, 3) { return InitializeCriticalSectionAndSpinCount_impl(); }
WINAPI_EXPORT(K32, SetCriticalSectionSpinCount, 2)
{
    uint32_t cs = ARG(0);
    if (!void_vm_writable(cs, 24)) void_lift_trap(cs, "invalid critical-section storage");
    uint32_t previous = MEM32(cs + 20);
    /* Only one guest runs at a time; cs_enter parks to let the owner progress. */
    MEM32(cs + 20) = cs_effective_spin(ARG(1));
    return previous;
}
WINAPI_EXPORT(K32, DeleteCriticalSection, 1) { MEM32(ARG(0) + 12) = 0; MEM32(ARG(0) + 8) = 0; return 0; }

#if SS_PARALLEL_GUEST_BUILD
/* Parallel mode: the owner word is a real lock, so these run without the host lock (core.c thunk_nolock); under it
 * every enter and leave of any guest thread waited for the presenter's D3D calls. A waiter registers in cs_waiters
 * BEFORE its last try and a leaver frees the owner BEFORE it reads cs_waiters, so one of the two sees the other; the
 * waiter holds cs_lock from that try until it sleeps, so the generation cannot move in between. */
enum { CS_SPIN = 200 };
static int cs_try(uint32_t cs, uint32_t tid)
{
    uint32_t *owner = (uint32_t *)&MEM32(cs + 12), seen = __atomic_load_n(owner, __ATOMIC_RELAXED), none = 0;
    if (seen == tid) { MEM32(cs + 8) += 1; MEM32(cs + 4) += 1; return 1; }
    if (seen || !__atomic_compare_exchange_n(owner, &none, tid, 0, __ATOMIC_SEQ_CST, __ATOMIC_RELAXED)) return 0;
    MEM32(cs + 8) = 1;
    MEM32(cs + 4) = 0;
    return 1;
}
static void cs_enter_parallel(uint32_t cs)
{
    uint32_t tid = void_thread_id();
    if (cs_try(cs, tid)) return;
    for (int i = 0; i < CS_SPIN; ++i) {
        __asm__ __volatile__("yield");
        if (!__atomic_load_n((uint32_t *)&MEM32(cs + 12), __ATOMIC_RELAXED) && cs_try(cs, tid)) return;
    }
    void_blocking_begin();
    pthread_mutex_lock(&cs_lock);
    __atomic_add_fetch(&cs_waiters, 1, __ATOMIC_SEQ_CST);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);   /* Armv8 may read the owner before the count above is visible: a lost wake-up */
    void_thread *self = void_thread_self();
    self->blocked_cs = cs;
    while (!cs_try(cs, tid)) {
        uint64_t seen = cs_generation;
        while (cs_generation == seen) pthread_cond_wait(&cs_cond, &cs_lock);
    }
    self->blocked_cs = 0;
    __atomic_sub_fetch(&cs_waiters, 1, __ATOMIC_SEQ_CST);
    pthread_mutex_unlock(&cs_lock);
    void_blocking_end();
}
static void cs_leave_parallel(uint32_t cs)
{
    uint32_t tid = void_thread_id(), *owner = (uint32_t *)&MEM32(cs + 12);
    if (__atomic_load_n(owner, __ATOMIC_RELAXED) != tid) {
        void_log("[void] LeaveCriticalSection(%08X) by non-owner %u (owner %u)", cs, tid, MEM32(cs + 12));
        return;
    }
    if (--MEM32(cs + 8)) { MEM32(cs + 4) -= 1; return; }
    MEM32(cs + 4) = 0xFFFFFFFFu;
    __atomic_store_n(owner, 0, __ATOMIC_SEQ_CST);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    if (__atomic_load_n(&cs_waiters, __ATOMIC_SEQ_CST)) {
        pthread_mutex_lock(&cs_lock);
        ++cs_generation;
        pthread_cond_broadcast(&cs_cond);
        pthread_mutex_unlock(&cs_lock);
    }
}
#endif

static void cs_enter(uint32_t cs)
{
#if SS_PARALLEL_GUEST_BUILD
    if (void_parallel_guest()) { cs_enter_parallel(cs); return; }
    uint64_t trace_cs_start = now_ns();
    int trace_cs_contended = 0;
#endif
    uint32_t tid = void_thread_id();
    for (;;) {
        uint32_t owner = MEM32(cs + 12);
        if (!owner) {
            MEM32(cs + 12) = tid;
            MEM32(cs + 8) = 1;
            MEM32(cs + 4) = 0;
#if SS_PARALLEL_GUEST_BUILD
            void_trace_acquired("cs_enter", now_ns()-trace_cs_start, trace_cs_contended);
#endif
            return;
        }
        if (owner == tid) {
            MEM32(cs + 8) += 1;
            MEM32(cs + 4) += 1;
#if SS_PARALLEL_GUEST_BUILD
            void_trace_acquired("cs_enter", now_ns()-trace_cs_start, trace_cs_contended);
#endif
            return;
        }
#if SS_PARALLEL_GUEST_BUILD
        trace_cs_contended = 1;
#endif
        pthread_mutex_lock(&cs_lock);
        uint64_t seen = cs_generation;
        __atomic_add_fetch(&cs_waiters, 1, __ATOMIC_RELEASE);
        pthread_mutex_unlock(&cs_lock);
        void_blocking_begin();
        pthread_mutex_lock(&cs_lock);
#if SS_PARALLEL_GUEST_BUILD
        uint64_t cs_block_ns = 0;
        while (cs_generation == seen) { uint64_t before = wait_attr_enabled && void_parallel_guest() ? now_ns() : 0; pthread_cond_wait(&cs_cond, &cs_lock); if (before) cs_block_ns += now_ns() - before; }
        unsigned cs_slot = (cs >> 2) & 255;
        int cs_signaller = cs_signallers[cs_slot].cs == cs && cs_signallers[cs_slot].generation > seen ? cs_signallers[cs_slot].tid : 0;
#else
        while (cs_generation == seen) pthread_cond_wait(&cs_cond, &cs_lock);
#endif
        __atomic_sub_fetch(&cs_waiters, 1, __ATOMIC_RELEASE);
        pthread_mutex_unlock(&cs_lock);
#if SS_PARALLEL_GUEST_BUILD
        if (cs_block_ns && wait_attr_enabled) { pthread_mutex_lock(&wait_lock); attr_record(cs, -1, 0, cs_signaller, cs_block_ns); pthread_mutex_unlock(&wait_lock); }
#endif
        void_blocking_end();
    }
}

static void cs_leave(uint32_t cs)
{
#if SS_PARALLEL_GUEST_BUILD
    if (void_parallel_guest()) { cs_leave_parallel(cs); return; }
#endif
    uint32_t tid = void_thread_id();
    if (MEM32(cs + 12) != tid) {
        void_log("[void] LeaveCriticalSection(%08X) by non-owner %u (owner %u, caller %08X)",
            cs, tid, MEM32(cs + 12), g_cur_func);
        return;
    }
    if (--MEM32(cs + 8) == 0) {
        MEM32(cs + 12) = 0;
        MEM32(cs + 4) = 0xFFFFFFFFu;
        if (__atomic_load_n(&cs_waiters, __ATOMIC_ACQUIRE)) {
            pthread_mutex_lock(&cs_lock);
#if SS_PARALLEL_GUEST_BUILD
            if (wait_attr_enabled && void_parallel_guest()) { unsigned slot = (cs >> 2) & 255; cs_signallers[slot].cs = cs; cs_signallers[slot].tid = (int)syscall(SYS_gettid); cs_signallers[slot].generation = cs_generation + 1; }
#endif
            ++cs_generation;
            pthread_cond_broadcast(&cs_cond);
            pthread_mutex_unlock(&cs_lock);
        }
    } else {
        MEM32(cs + 4) -= 1;
    }
}

WINAPI_EXPORT(K32, EnterCriticalSection, 1) { cs_enter(ARG(0)); return 0; }
WINAPI_EXPORT(K32, LeaveCriticalSection, 1) { cs_leave(ARG(0)); return 0; }
WINAPI_EXPORT(K32, TryEnterCriticalSection, 1)
{
#if SS_PARALLEL_GUEST_BUILD
    if (void_parallel_guest()) return cs_try(ARG(0), void_thread_id());
#endif
    uint32_t cs = ARG(0), tid = void_thread_id(), owner = MEM32(cs + 12);
    if (owner && owner != tid) return 0;
    cs_enter(cs);
    return 1;
}

/* Interlocked operations (gen 23, P2): real seq_cst atomics on the guest
 * address, so they stay correct once guest threads run without the machine
 * lock (parallel-guest). A misaligned target (x86 allows it, ARM64 atomics
 * fault) falls back to the plain read-modify-write, which is only atomic
 * under the machine lock. The game's lifted code has no real lock-prefixed
 * RMW of its own (gen 23 scan): Havok and the engine use these imports. */
#define K32_ATOMIC32(a) ((uint32_t *)&MEM32(a))
WINAPI_EXPORT(K32, InterlockedIncrement, 1)
{
    if (ARG(0) & 3u) return ++MEM32(ARG(0));
    return __atomic_add_fetch(K32_ATOMIC32(ARG(0)), 1u, __ATOMIC_SEQ_CST);
}
WINAPI_EXPORT(K32, InterlockedDecrement, 1)
{
    if (ARG(0) & 3u) return --MEM32(ARG(0));
    return __atomic_sub_fetch(K32_ATOMIC32(ARG(0)), 1u, __ATOMIC_SEQ_CST);
}
WINAPI_EXPORT(K32, InterlockedExchange, 2)
{
    if (ARG(0) & 3u) { uint32_t old = MEM32(ARG(0)); MEM32(ARG(0)) = ARG(1); return old; }
    return __atomic_exchange_n(K32_ATOMIC32(ARG(0)), (uint32_t)ARG(1), __ATOMIC_SEQ_CST);
}
WINAPI_EXPORT(K32, InterlockedExchangeAdd, 2)
{
    if (ARG(0) & 3u) { uint32_t old = MEM32(ARG(0)); MEM32(ARG(0)) = old + ARG(1); return old; }
    return __atomic_fetch_add(K32_ATOMIC32(ARG(0)), (uint32_t)ARG(1), __ATOMIC_SEQ_CST);
}
WINAPI_EXPORT(K32, InterlockedCompareExchange, 3)
{
    uint32_t expected = ARG(2);
    if (ARG(0) & 3u) {
        uint32_t old = MEM32(ARG(0));
        if (old == expected) MEM32(ARG(0)) = ARG(1);
        return old;
    }
    __atomic_compare_exchange_n(K32_ATOMIC32(ARG(0)), &expected, (uint32_t)ARG(1), 0,
                                __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    return expected;
}

/* Events, mutexes, semaphores. Names are accepted and ignored except for
 * the single-instance mutex the launcher creates, which is process-local. */
/* For the watch over a picture that stopped (ss_hangwatch.c). It never blocks on a lock: a hung thread may hold it. */
static int hang_lock(pthread_mutex_t *mutex)
{
    for (int i = 0; i < 100; ++i) {
        if (!pthread_mutex_trylock(mutex)) return 1;
        struct timespec nap = { 0, 1000000 };
        nanosleep(&nap, NULL);
    }
    return 0;
}

void void_hang_threads(void)
{
    int registry = hang_lock(&threads_lock), waits = hang_lock(&wait_lock);
    if (!registry || !waits) void_log("[hang] busy:%s%s", registry ? "" : " thread list", waits ? "" : " wait lock");
    if (registry) {
        for (void_thread *t = all_threads; t; t = t->next_thread) {
            if (t->exited) continue;
            int tid = 0;
#if SS_PARALLEL_GUEST_BUILD
            tid = (int)t->tt_tid;
#endif
            char text[700];
            int n = snprintf(text, sizeof text, "[hang] guest %u tid %d start %08X%s%s", t->id, tid, t->start,
                             t->owned ? " runs" : "", t->suspended ? " suspended" : "");
#if SS_PARALLEL_GUEST_BUILD
            /* Holds the host lock, or waits for it: its stack in the report tells which. */
            const char *site = t->host_state.site;
            if (t->host_state.depth)
                n += snprintf(text + n, sizeof text - (size_t)n, " host lock %u %s", t->host_state.depth, site ? site : "");
#endif
            uint32_t cs = __atomic_load_n(&t->blocked_cs, __ATOMIC_RELAXED);
            if (cs) n += snprintf(text + n, sizeof text - (size_t)n, " critical section %08X owner %u", cs, MEM32(cs + 12));
            for (object_waiter *w = waits ? object_waiters : NULL; w; w = w->next) {
                if (w->cond != &t->wait_cond) continue;
                for (int i = 0; i < w->count && i < 6 && n < (int)sizeof text - 100; ++i) {
                    void_object *o = w->objects[i];
                    n += snprintf(text + n, sizeof text - (size_t)n, " waits %p kind %d manual %d signaled %d count %d owner %u",
                                  (void *)o, o->kind, o->manual_reset, o->signaled, o->count, o->owner);
                }
            }
            void_log("%s", text);
        }
        pthread_mutex_unlock(&threads_lock);
    }
    if (waits) {
        int all = 0;
        for (object_waiter *w = object_waiters; w; w = w->next) ++all;
        pthread_mutex_unlock(&wait_lock);
        void_log("[hang] waiters %d, critical section waiters %u", all, __atomic_load_n(&cs_waiters, __ATOMIC_RELAXED));
    }
    extern int void_host_lock_word(void);
    void_log("[hang] host lock word %d", void_host_lock_word());
}

/* Every wait looks at its condition again after a wake-up, so waking all of them changes nothing but a wake-up that was lost. */
void void_hang_wake(void)
{
    if (hang_lock(&wait_lock)) {
        for (object_waiter *w = object_waiters; w; w = w->next) pthread_cond_broadcast(w->cond);
        pthread_cond_broadcast(&wait_cond);
        pthread_mutex_unlock(&wait_lock);
    }
    if (hang_lock(&cs_lock)) {
        ++cs_generation;
        pthread_cond_broadcast(&cs_cond);
        pthread_mutex_unlock(&cs_lock);
    }
}

/* Switch "hang-test": the calling thread sleeps on an event that is set without a wake-up, which is what a lost one looks
 * like. Only void_hang_wake() can end this sleep. */
static void *hang_test_set(void *object)
{
    struct timespec nap = { 1, 0 };
    nanosleep(&nap, NULL);
    pthread_mutex_lock(&wait_lock);
    ((void_object *)object)->signaled = 1;
    pthread_mutex_unlock(&wait_lock);
    return NULL;
}

void void_hang_test(void)
{
    void_object *o = void_object_new(VOID_OBJ_EVENT, 0);
    uint32_t handle = void_handle_new(o);
    pthread_t setter;
    if (pthread_create(&setter, NULL, hang_test_set, o)) return;
    pthread_detach(setter);
    void_log("[hang] test: a wait whose wake-up is lost");
    uint64_t begin = now_ns();
    void_wait(1, &handle, 0, INFINITE_);
    void_log("[hang] test: over after %.1f s", (double)(now_ns() - begin) / 1e9);
}

uint32_t void_event_create(int manual, int initial)
{
    void_object *o = void_object_new(VOID_OBJ_EVENT, 0);
    o->manual_reset = manual;
    o->signaled = initial;
    return void_handle_new(o);
}

typedef struct named_event {
    char *name;
    void_object *object;
    struct named_event *next;
} named_event;
static named_event *named_events;
static pthread_mutex_t event_names_lock = PTHREAD_MUTEX_INITIALIZER;

static void named_event_destroy(void_object *object)
{
    named_event *entry = object->data;
    pthread_mutex_lock(&event_names_lock);
    named_event **link = &named_events;
    while (*link && *link != entry) link = &(*link)->next;
    if (*link) *link = entry->next;
    pthread_mutex_unlock(&event_names_lock);
    free(entry->name); free(entry);
}

static char *event_name(uint32_t address, int wide, uint32_t *error)
{
    *error = 0;
    if (!address) return NULL;
    unsigned width = wide ? 2 : 1;
    for (uint32_t i = 0; i <= 32767; ++i) {
        uint64_t at = (uint64_t)address + (uint64_t)i * width;
        if (at + width > 0x100000000ull || !void_vm_readable((uint32_t)at, width)) { *error = 998; return NULL; }
        if (wide ? !MEM16((uint32_t)at) : !MEM8((uint32_t)at)) {
            char *name = wide ? void_wstr_utf8(address) : void_astr_utf8(address);
            if (!name) { *error = ERROR_NOT_ENOUGH_MEMORY_; return NULL; }
            /* Local\\X and X identify the same virtual session object. */
            if (!strncmp(name, "Local\\", 6)) memmove(name, name + 6, strlen(name + 6) + 1);
            return name;
        }
    }
    *error = 206; return NULL;
}

static uint32_t event_named_api(int wide, int create)
{
    uint32_t previous_error = void_get_last_error();
    uint32_t error, access = create ? 0x1F0003u : ARG(0);
    char *name = event_name(ARG(create ? 3 : 2), wide, &error);
    if (error) { void_set_last_error(error); return 0; }
    if (!name || !*name) {
        int null_name = !name;
        free(name);
        if (!create) { void_set_last_error(null_name ? ERROR_INVALID_PARAMETER_ : ERROR_INVALID_HANDLE_); return 0; }
        uint32_t event = void_event_create(ARG(1) != 0, ARG(2) != 0);
        void_set_last_error(0); return event;
    }
    if (access == 0x02000000u || access == 0x10000000u) access = 0x1F0003u;
    if (access & ~0x1F0003u) { free(name); void_set_last_error(ERROR_ACCESS_DENIED_); return 0; }
    /* Named events and mutexes share the process object namespace. */
    pthread_mutex_lock(&event_names_lock);
    void_object *object = NULL;
    for (named_event *entry = named_events; entry; entry = entry->next) {
        if (strcmp(entry->name, name)) continue;
        if (entry->object->kind != VOID_OBJ_EVENT) {
            pthread_mutex_unlock(&event_names_lock); free(name);
            void_set_last_error(ERROR_INVALID_HANDLE_); return 0;
        }
        pthread_mutex_lock(&handle_lock);
        if (entry->object->refs > 0) { object = entry->object; ++object->refs; }
        pthread_mutex_unlock(&handle_lock);
        if (object) break;
    }
    uint32_t handle;
    if (object) {
        pthread_mutex_unlock(&event_names_lock);
        free(name); handle = void_handle_new(object);
        error = create ? 183u : previous_error; /* ERROR_ALREADY_EXISTS; Open preserves LastError. */
    } else if (!create) {
        pthread_mutex_unlock(&event_names_lock); free(name);
        void_set_last_error(ERROR_FILE_NOT_FOUND_); return 0;
    } else {
        handle = void_event_create(ARG(1) != 0, ARG(2) != 0);
        object = void_handle_get(handle, VOID_OBJ_EVENT);
        named_event *entry = calloc(1, sizeof *entry);
        if (!entry) void_fatal("named event allocation failed");
        entry->name = name; entry->object = object; entry->next = named_events;
        named_events = entry; object->data = entry; object->destroy = named_event_destroy;
        pthread_mutex_unlock(&event_names_lock); error = 0;
    }
    pthread_mutex_lock(&handle_lock);
    handle_access[handle_index(handle)] = access;
    pthread_mutex_unlock(&handle_lock);
    HANDLE_PUBLISH();
    void_set_last_error(error); return handle;
}
WINAPI_EXPORT(K32, CreateEventA, 4) { return event_named_api(0, 1); }
WINAPI_EXPORT(K32, CreateEventW, 4) { return event_named_api(1, 1); }
WINAPI_EXPORT(K32, OpenEventA, 3) { return event_named_api(0, 0); }
WINAPI_EXPORT(K32, OpenEventW, 3) { return event_named_api(1, 0); }

uint32_t void_event_op(uint32_t h, int op)
{
    void_object *o = void_handle_get(h, VOID_OBJ_EVENT);
    if (!o) { void_set_last_error(ERROR_INVALID_HANDLE_); return 0; }
    if (!event_handle_allows(h, 2)) { void_set_last_error(ERROR_ACCESS_DENIED_); return 0; }
    pthread_mutex_lock(&wait_lock);
    if (op) signal_note(o);
    if (op == 1) { o->signaled = 1; wait_notify(o); }
    else if (op == 0) o->signaled = 0;
    else { o->signaled = 1; wait_notify(o); }
    pthread_mutex_unlock(&wait_lock);
    if (op == 2) {
        /* PulseEvent: release current waiters, then reset. */
        void_blocking_begin();
        sched_yield();
        void_blocking_end();
        pthread_mutex_lock(&wait_lock);
        o->signaled = 0;
        pthread_mutex_unlock(&wait_lock);
    }
    return 1;
}

WINAPI_EXPORT(K32, SetEvent, 1) { return void_event_op(ARG(0), 1); }
WINAPI_EXPORT(K32, ResetEvent, 1) { return void_event_op(ARG(0), 0); }
WINAPI_EXPORT(K32, PulseEvent, 1) { return void_event_op(ARG(0), 2); }

static uint32_t create_mutex(int initial_owner)
{
    void_object *o = void_object_new(VOID_OBJ_MUTEX, 0);
    if (initial_owner) { o->owner = void_thread_id(); o->recursion = 1; }
    void_set_last_error(0);
    return void_handle_new(o);
}

static uint32_t ss_mutex_api(int wide,int create)
{
    uint32_t error; char *name=event_name(ARG(2),wide,&error);
    if(error){void_set_last_error(error);return 0;}
    if(!name||!*name){free(name);if(create)return create_mutex(ARG(1)!=0);
        void_set_last_error(ERROR_INVALID_PARAMETER_);return 0;}
    pthread_mutex_lock(&event_names_lock);
    void_object *object=NULL;
    for(named_event *e=named_events;e;e=e->next)if(!strcmp(name,e->name)){
        if(e->object->kind!=VOID_OBJ_MUTEX){pthread_mutex_unlock(&event_names_lock);free(name);void_set_last_error(ERROR_INVALID_HANDLE_);return 0;}
        pthread_mutex_lock(&handle_lock);if(e->object->refs>0){object=e->object;++object->refs;}pthread_mutex_unlock(&handle_lock);break;
    }
    uint32_t handle;
    if(object){pthread_mutex_unlock(&event_names_lock);free(name);handle=void_handle_new(object);void_set_last_error(create?183:0);return handle;}
    if(!create){pthread_mutex_unlock(&event_names_lock);free(name);void_set_last_error(ERROR_FILE_NOT_FOUND_);return 0;}
    handle=create_mutex(ARG(1)!=0);object=void_handle_get(handle,VOID_OBJ_MUTEX);
    named_event *e=calloc(1,sizeof *e);if(!e)void_fatal("mutex namespace allocation failed");
    e->name=name;e->object=object;e->next=named_events;named_events=e;object->data=e;object->destroy=named_event_destroy;
    pthread_mutex_unlock(&event_names_lock);return handle;
}
WINAPI_EXPORT(K32, CreateMutexA, 3) { return ss_mutex_api(0,1); }
WINAPI_EXPORT(K32, CreateMutexW, 3) { return ss_mutex_api(1,1); }
WINAPI_EXPORT(K32, OpenMutexA, 3) { return ss_mutex_api(0,0); }
static uint32_t release_mutex(uint32_t handle)
{
    void_object *o = void_handle_get(handle, VOID_OBJ_MUTEX);
    if (!o) { void_set_last_error(ERROR_INVALID_HANDLE_); return 0; }
    pthread_mutex_lock(&wait_lock);
    if (o->owner != void_thread_id()) { pthread_mutex_unlock(&wait_lock); void_set_last_error(ERROR_NOT_OWNER_); return 0; }
    if (--o->recursion == 0) { o->owner = 0; signal_note(o); wait_notify(o); }
    pthread_mutex_unlock(&wait_lock);
    return 1;
}
WINAPI_EXPORT(K32, ReleaseMutex, 1) { return release_mutex(ARG(0)); }

static uint32_t create_semaphore(int initial, int maximum)
{
    void_object *o = void_object_new(VOID_OBJ_SEMAPHORE, 0);
    o->count = initial;
    o->max_count = maximum;
    return void_handle_new(o);
}

WINAPI_EXPORT(K32, CreateSemaphoreA, 4) { return create_semaphore((int)ARG(1), (int)ARG(2)); }
WINAPI_EXPORT(K32, CreateSemaphoreW, 4) { return create_semaphore((int)ARG(1), (int)ARG(2)); }
static uint32_t release_semaphore(uint32_t handle, uint32_t count, uint32_t previous_ptr)
{
    void_object *o = void_handle_get(handle, VOID_OBJ_SEMAPHORE);
    if (!o) { void_set_last_error(ERROR_INVALID_HANDLE_); return 0; }
    pthread_mutex_lock(&wait_lock);
    int previous = o->count;
    if ((int)count <= 0 || previous + (int)count > o->max_count) {
        pthread_mutex_unlock(&wait_lock);
        void_set_last_error(0x12Au);  /* ERROR_TOO_MANY_POSTS */
        return 0;
    }
    o->count += (int)count;
    signal_note(o);
    wait_notify(o);
    pthread_mutex_unlock(&wait_lock);
    if (previous_ptr) MEM32(previous_ptr) = (uint32_t)previous;
    return 1;
}
WINAPI_EXPORT(K32, ReleaseSemaphore, 3) { return release_semaphore(ARG(0), ARG(1), ARG(2)); }

/* Native 409A20 -> 409800 / 4099E0 / 4098E0 / 4099D0, only at
 * A190D3 and A18D69. Guest memory remains exclusively machine-owned.
 * Ready bookkeeping waits consume normally, without a gratuitous handoff.
 * A real timed park releases once; contended protocol/guard waits may also
 * release, as required to let the owner finish. No timeout is extended. */
int ss_jobwait_native(uint32_t object, uint32_t guard, uint32_t timeout)
{
    if (!jobwait_enabled) return 0;
    uint32_t gate = MEM32(object), wake = MEM32(object + 4);
    uint32_t lock = MEM32(object + 8), guard_handle = MEM32(guard);
    if (timeout != 5 || !MEM8(guard + 4) ||
        !void_handle_get(gate, VOID_OBJ_SEMAPHORE) ||
        !void_handle_get(wake, VOID_OBJ_SEMAPHORE) ||
        !void_handle_get(lock, VOID_OBJ_MUTEX) ||
        !void_handle_get(guard_handle, VOID_OBJ_MUTEX)) {
        ++jobwait_falls; return 0;
    }
    ++jobwait_hits;
    jobwait_active = 1;
    void_wait(1, &gate, 0, INFINITE_);
    ++MEM32(object + 0x14);                  /* 409800 registration */
    release_semaphore(gate, 1, 0);
    release_mutex(guard_handle);
    MEM8(guard + 4) = 0;
    uint32_t success = void_wait(1, &wake, 0, timeout) == WAIT_OBJECT_0_;
    void_wait(1, &lock, 0, INFINITE_);
    uint32_t notify = MEM32(object + 0x18);
    uint32_t gone = MEM32(object + 0x10);
    if (notify) {
        if (!success) {
            uint32_t pending = MEM32(object + 0x14);
            if (pending) MEM32(object + 0x14) = pending - 1;
            else MEM32(object + 0x10) = gone + 1;
        }
        MEM32(object + 0x18) = notify - 1;
        if (notify == 1) {
            if (MEM32(object + 0x14)) {
                release_semaphore(gate, 1, 0);
                notify = 0;
            } else if (MEM32(object + 0x10)) MEM32(object + 0x10) = 0;
        }
    } else {
        MEM32(object + 0x10) = gone + 1;
        if (gone + 1 == 0x7fffffffu) {
            void_wait(1, &gate, 0, INFINITE_);
            MEM32(object + 0x14) -= MEM32(object + 0x10);
            release_semaphore(gate, 1, 0);
            MEM32(object + 0x10) = 0;
        }
    }
    release_mutex(lock);
    if (notify == 1) {
        while (gone--) void_wait(1, &wake, 0, INFINITE_);
        release_semaphore(gate, 1, 0);
    }
    uint32_t result = void_wait(1, &guard_handle, 0, INFINITE_);
    MEM8(guard + 4) = 1;
    jobwait_active = 0;
    g_eax = (result & 0xffffff00u) | success;
    g_ecx = guard;
    return 1;
}

void ss_jobwait_dispatch(void)
{
    extern void sub_00409A20(void);
#if SS_PARALLEL_GUEST_BUILD
    if (__builtin_expect(!jobwait_enabled, 1)) {
        /* The two callers are the loops of the job workers (A190D3: while the queue is empty) and of the job scheduler
         * (A18D69: while its flag is 0), on the engine's condition variable with a 5 ms timeout. Both ignore the result
         * and only read that one value again, under the section's mutex. It is changed in two places only, A18F90 (adds
         * jobs, notify_all) and A18C80 (sets the flag, notify_one), both under the same mutex: a timeout never finds
         * anything new. So a longer wait changes nothing but the 40 or more idle wake-ups per frame. It stays finite:
         * a notify this reading missed would cost one hitch, not a hang. */
        if (job_wait_ms && MEM32(g_esp + 8) == 5u) MEM32(g_esp + 8) = job_wait_ms;
        sub_00409A20();
        return;
    }
#endif
    /* Called straight from lifted code (no thunk): handle tables are host state (parallel-guest). */
    int parallel = void_parallel_guest();
#if SS_PARALLEL_GUEST_BUILD
    const char *trace_previous = void_trace_site("direct_wait_dispatch");
#endif
    if (parallel) void_host_lock();
    int native = ss_jobwait_native(g_ecx, MEM32(g_esp + 4), MEM32(g_esp + 8));
    if (parallel) void_host_unlock();
#if SS_PARALLEL_GUEST_BUILD
    void_trace_site(trace_previous);
#endif
    if (native)
        g_esp += 12; /* original thiscall ret 8, including return sentinel */
    else sub_00409A20();
}

WINAPI_EXPORT(K32, WaitForSingleObject, 2)
{
    uint32_t h = ARG(0);
    return void_wait(1, &h, 0, ARG(1));
}

WINAPI_EXPORT(K32, WaitForSingleObjectEx, 3)
{
    uint32_t h = ARG(0);
    return void_wait(1, &h, 0, ARG(1));
}

WINAPI_EXPORT(K32, WaitForMultipleObjects, 4)
{
    uint32_t count = ARG(0), list[64];
    if (!count || count > 64) { void_set_last_error(ERROR_INVALID_PARAMETER_); return WAIT_FAILED_; }
    for (uint32_t i = 0; i < count; ++i) list[i] = MEM32(ARG(1) + 4 * i);
    return void_wait((int)count, list, ARG(2) != 0, ARG(3));
}

static void sleep_trace_record(uint32_t ret, uint32_t parent, uint32_t ms, uint64_t ns)
{
    unsigned i;
    for (i = 0; i < SLEEP_TRACE_SITES; ++i) {
        struct sleep_trace_site *p = &sleep_sites[i];
        if (!p->n || (p->ret == ret && p->parent == parent)) {
            p->ret = ret; p->parent = parent; ++p->n; p->req_ms += ms; p->ns += ns; break;
        }
    }
    if (i == SLEEP_TRACE_SITES) ++sleep_trace_overflow;
}

static void sleep_ms(uint32_t ms)
{
#if SS_PARALLEL_GUEST_BUILD
    int lean = wait_lean();
    if (!lean || wait_attr_enabled) tt_sample_cpu();   /* a system call */
    tt_add(TT_SLEEP_CALLS, 1);
    tt_add(ms == 0 ? TT_SLEEP0 : ms == 1 ? TT_SLEEP1 : TT_SLEEPN, 1);
#endif
    /* Capture before releasing the machine: global guest registers belong to
     * another guest while this thread is blocked. */
    int main_thread = t_self && t_self->id ==
        atomic_load_explicit(&presenting_thread_id, memory_order_relaxed);
    int trace = ms && sleep_trace && main_thread;
    uint32_t ret = ms && main_thread && (sleep_trace || sleep_skip) ? MEM32(g_esp) : 0;
    uint32_t parent = main_thread && (sleep_trace || sleep_skip) ? sleep_parent : 0;
    /* 558A01 is solely the timer accumulator's >=5-tick throttle; it has no
     * worker predicate or completion result. The host-clock scheduler already
     * bypasses this call (hook_scheduler_fps). Preserve the earlier remainder
     * wait at 5589D5, all QPC/accumulator/tick math, and ordinary Sleep sites.
     * Yield still lets queued guests progress before this thread continues. */
    int throttle_skip = ms == 5 && ret == 0x00558A03u;
    /* 558800 already put the new poll result in ESI. The comparison at
     * 55880A uses these saved values, so != means this iteration will leave
     * the inner poll loop regardless of any other guest running meanwhile. */
    int poll_skip = ms == 1 && ret == 0x00405CEBu && parent == 0x00558807u && g_esi != g_edi;
    if (sleep_skip && main_thread && (throttle_skip || poll_skip)) {
        if (throttle_skip) ++sleep_skipped;
        else ++sleep_poll_skipped;
        if (trace) sleep_trace_record(ret, parent, ms, 0);
        ms = 0;
    }
    if (!ms) {
        if (machine_contended()) yield_hook();
        else { atomic_fetch_add_explicit(&handoff_sched_yields, 1, memory_order_relaxed); sched_yield(); }
        return;
    }
#if SS_PARALLEL_GUEST_BUILD
    if (lean) park_begin(t_self); else
#endif
    void_blocking_begin();
    struct timespec ts = { (time_t)(ms / 1000u), (long)(ms % 1000u) * 1000000L };
    uint64_t start = trace ? now_ns() : 0;
#if SS_PARALLEL_GUEST_BUILD
    uint64_t tt_sleep_start = now_ns();
#endif
    /* Match the periodic helpers by thread entry and interval, only with the frame loop parked. */
    extern int void_android_background_wait(unsigned);
    int helper = t_self && ((ms == 10 && t_self->start == 0x100471BCu) ||
                            (ms == 5 && t_self->start == 0x00405EC0u));
    if (!helper || !void_android_background_wait(ms))
        while (nanosleep(&ts, &ts) && errno == EINTR) {}
#if SS_PARALLEL_GUEST_BUILD
    uint64_t slept_ns = now_ns() - tt_sleep_start;
    tt_add(TT_SLEEP_NS, slept_ns);
    if (slept_ns >= 1000000ull && wait_attr_enabled && void_parallel_guest()) { pthread_mutex_lock(&wait_lock); attr_record(0, -2, 0, 0, slept_ns); pthread_mutex_unlock(&wait_lock); }
#endif
    uint64_t elapsed = trace ? now_ns() - start : 0;
#if SS_PARALLEL_GUEST_BUILD
    if (lean) park_end(t_self); else
#endif
    void_blocking_end();
    if (trace) sleep_trace_record(ret, parent, ms, elapsed);
}

WINAPI_EXPORT(K32, Sleep, 1) { sleep_ms(ARG(0)); return 0; }
WINAPI_EXPORT(K32, SleepEx, 2) { sleep_ms(ARG(0)); return 0; }
WINAPI_EXPORT(K32, SwitchToThread, 0) { sleep_ms(0); return 1; }

/* Lifted calls normally push RECOMP_RETADDR, not an x86 PC. Narrow generated
 * wrappers restore the known FF15/register-call continuation for diagnostics.
 * Win32 imports pop it through WINAPI_EXPORT; no guest control flow uses it. */
void ss_sleep_import(uint32_t ret, uint32_t target)
{
    if (sleep_trace || sleep_skip) MEM32(g_esp) = ret;
    void_resolve(target)();
}

/* sub_405CE0 is the game's generic millisecond-sleep wrapper, used by many
 * unrelated loops. Keep one TLS parent so those loops can be distinguished. */
void ss_sleep_parent_call(uint32_t ret)
{
    extern void sub_00405CE0(void);
    uint32_t previous = sleep_parent;
    if (sleep_trace || sleep_skip) sleep_parent = ret;
    sub_00405CE0();
    sleep_parent = previous;
}

/* Observes the exact finalized tick argument passed at guest 558A2F, never
 * changes it. Two ticks represent the stock 1/30-second scheduler quantum. */
void ss_sleep_tick_sample(uint32_t ticks)
{
    if (sleep_trace && t_self && t_self->id ==
        atomic_load_explicit(&presenting_thread_id, memory_order_relaxed)) {
        sleep_sim_ticks += ticks;
        ++sleep_sim_updates;
    }
}

/* ---------------------------------------------------------------- threads */
/* A CreateThread thread that has left the guest for good: its guest stack,
 * TIB and static TLS go back, as Windows frees a thread's stack when the
 * thread ends whether or not its handle is still open. They used to stay for
 * the life of the process, and each race starts guest threads of its own
 * whose handles the game keeps: about 3.5 MiB of 1 MiB stacks per race
 * (Pixel 10a, 2026-11-06). Unlinked under threads_lock first, so TlsAlloc,
 * TlsFree and affinity changes, which walk every thread and write into its
 * TIB, never reach a freed one. The record stays for its handles. */
static void thread_release_guest(void_thread *t)
{
    pthread_mutex_lock(&threads_lock);
    for (void_thread **link = &all_threads; *link; link = &(*link)->next_thread)
        if (*link == t) { *link = t->next_thread; break; }
    t->next_thread = NULL;
    for (uint32_t i = 0; i < STATIC_TLS_MODULES; ++i) if (t->tls_alloc[i]) { void_gfree(t->tls_alloc[i]); t->tls_alloc[i] = 0; }
    pthread_mutex_unlock(&threads_lock);
    void_gfree(t->static_tls);
    t->static_tls = 0;
    void_vm_free(t->stack_lo, 0, 0x8000u);   /* MEM_RELEASE */
    void_vm_free(t->tib, 0, 0x8000u);
    t->stack_lo = t->stack_hi = t->tib = 0;
}

/* The last reference to an exited CreateThread thread: its record. */
static void thread_object_destroy(void_object *o)
{
    void_thread *t = (void_thread *)o->data;
    o->data = NULL;
    if (t && t->guest_owned && t->exited) free(t);
}

/* Every guest thread waits while another holds the machine, so a holder on a
 * little core stretches everyone's time: on the Helio G90T the Sound.dll
 * stream thread decoded Vorbis on an A55 (cpu_capacity 435 against the A76's
 * 1024) while the main thread waited for the machine. Guest threads run on
 * the biggest cores (cpu_capacity, else the highest maximum frequency).
 * Host threads may inherit their creator's mask; this code does not restore
 * a default mask for the mixer or workers created inside a driver.
 * VOID_BIG_CORES=0 turns this off. */
static cpu_set_t big_cores;
static int big_cores_count;
static pthread_once_t big_cores_once = PTHREAD_ONCE_INIT;
static cpu_set_t native_worker_original_mask;
static int native_worker_original_valid;
/* userdata "guest-one-core" (SS_GUEST_ONE_CORE): absent = auto, else 0 or 1. The machine lock runs one guest
 * thread at a time. On a cluster of equal cores that single stream of work hops between them, every hand-over
 * pays a cross-core wake-up, and the governor sees each core as partly idle: 4 x Cortex-A73 stayed at ~1340 of
 * 2016 MHz (ONYX GALILEO3, 2026-12-22). With every guest thread, FMOD producer included, on ONE core of the
 * fastest cluster the clock stays at 2001 MHz. auto is limited to that measured class: a slower cluster exists
 * and the fastest one has two or more cores of one maximum frequency below 2.3 GHz. An explicit guest-cores,
 * VOID_BIG_CORES or affinity setting wins over auto, and a parallel-guest build never uses the policy: there
 * the guest threads do run side by side. Which core of the cluster: 5 s scheduler traces with the guest on each
 * of cpu4..7 showed 0.1-0.4 % foreign work and ~700-900 interrupts/s on all four, so any will do; it starts on
 * the last one and moves only when the kernel keeps refusing that core (pin_one_core). */
enum { ONE_CORE_AUTO_BELOW_KHZ = 2300000, ONE_CORE_MOVE_MS = 3000 };
static _Atomic int one_core_cpu = -1;        /* -1: off. Set in big_cores_init, moved by pin_one_core */
static cpu_set_t one_core_cluster;           /* the allowed cores of the fastest cluster */

static long cpu_value(int cpu, const char *name)
{
    char path[96];
    snprintf(path, sizeof path, "/sys/devices/system/cpu/cpu%d/%s", cpu, name);
    FILE *f = fopen(path, "r");
    if (!f) return -1;
    long value = -1;
    if (fscanf(f, "%ld", &value) != 1) value = -1;
    fclose(f);
    return value;
}

/* userdata "guest-exclusive" (SS_GUEST_EXCLUSIVE=1, default off): every 2 s, the threads of this process whose
 * mask is not exactly the guest cores (render, HWUI RenderThread, Mali driver, binder, the Java main thread) lose
 * the guest cores, so the serialized guest machine does not share its core with them. Guest threads keep their pin
 * (repin_if_due restores it anyway); a thread that would be left without CPUs is not touched. */
static void *guest_exclusive_sweeper(void *unused)
{
    (void)unused;
    pthread_setname_np(pthread_self(), "ss-excl");
    for (unsigned round = 0;; ++round) {
        int moved = 0, seen = 0, one = one_core_cpu;
        cpu_set_t guest = big_cores;
        if (one >= 0) { CPU_ZERO(&guest); CPU_SET(one, &guest); }
        DIR *dir = opendir("/proc/self/task");
        if (dir) {
            struct dirent *entry;
            while ((entry = readdir(dir))) {
                if (entry->d_name[0] < '0' || entry->d_name[0] > '9') continue;
                pid_t tid = (pid_t)atoi(entry->d_name);
                cpu_set_t mask, keep;
                if (sched_getaffinity(tid, sizeof mask, &mask)) continue;
                ++seen;
                if (CPU_EQUAL(&mask, &guest)) continue;
                int left = 0, overlap = 0;
                CPU_ZERO(&keep);
                for (int cpu = 0; cpu < CPU_SETSIZE; ++cpu) {
                    if (!CPU_ISSET(cpu, &mask)) continue;
                    if (CPU_ISSET(cpu, &guest)) overlap = 1;
                    else { CPU_SET(cpu, &keep); ++left; }
                }
                if (overlap && left && !sched_setaffinity(tid, sizeof keep, &keep)) ++moved;
            }
            closedir(dir);
        }
        if (moved && round < 30) void_log("[excl] round %u: %d of %d threads moved off the guest cores", round, moved, seen);
        sleep(2);
    }
    return NULL;
}

/* value: the per-cpu capacity (or maximum frequency) big_cores_init read; overridden: the player chose the guest cores. */
static void one_core_init(const long *value, int cpus, int overridden)
{
    const char *flag = getenv("SS_GUEST_ONE_CORE");
    int forced = flag && !strcmp(flag, "1"), slower = 0, cores = 0, uneven = 0, pick = -1;
    long best = 0, khz = 0;
    CPU_ZERO(&one_core_cluster);
    for (int i = 0; i < cpus; ++i) if (value[i] > best) best = value[i];
    for (int i = 0; i < cpus; ++i) {
        if (value[i] != best) { slower = 1; continue; }
        long f = cpu_value(i, "cpufreq/cpuinfo_max_freq");
        if (f > 0 && khz && f != khz) uneven = 1;
        if (f > khz) khz = f;
        ++cores;
        /* The mask leaves out offline cores and those outside the app's cpuset. */
        if (native_worker_original_valid && CPU_ISSET(i, &native_worker_original_mask)) { pick = i; CPU_SET(i, &one_core_cluster); }
    }
    const char *off = NULL;
#if SS_PARALLEL_GUEST_BUILD
    if (void_parallel_guest()) off = "parallel guest threads";   /* the serial mode of this build keeps the policy */
    else
#endif
    if (flag && !strcmp(flag, "0")) off = "setting 0";
    else if (ss_affinity_enabled()) off = "affinity policy set";
    else if (pick < 0) off = "no allowed core in the fastest cluster";
    else if (!forced && overridden) off = "guest cores set";
    else if (!forced && (!slower || cores < 2 || uneven || khz <= 0 || khz >= ONE_CORE_AUTO_BELOW_KHZ)) off = "not the measured CPU class";
    if (!off) {
        one_core_cpu = pick;
        void_log("[one-core] on (%s): all guest threads and the FMOD producer on cpu%d; fastest cluster: %d cores, %ld kHz",
                 forced ? "setting 1" : "auto", pick, cores, khz);
    } else void_log("[one-core] off: %s; fastest cluster: %d cores, %ld kHz%s%s", off, cores, khz,
                    uneven ? ", uneven" : "", slower ? "" : ", no slower cluster");
}

/* 1: the calling guest thread is on the one core. The kernel refuses a core that is offline or that Qualcomm's
 * core_ctl has isolated (EINVAL). core_ctl does that in the middle of a race too, for a moment, and a core the
 * guest has just moved to counts as idle and can be isolated next. So a refused call leaves the thread to the
 * old masks, the next re-pin tries the same core again, and only a core refused for ONE_CORE_MOVE_MS is given
 * up for another. */
static int pin_one_core(void)
{
    static _Atomic uint64_t refused_from;
    static _Atomic int refusals, moves;
    int cpu = one_core_cpu;
    if (cpu < 0) return 0;
    cpu_set_t mask;
    CPU_ZERO(&mask);
    CPU_SET(cpu, &mask);
    if (!sched_setaffinity(0, sizeof mask, &mask)) {
        if (atomic_load_explicit(&refused_from, memory_order_relaxed)) atomic_store(&refused_from, 0);
        return 1;
    }
    int error = errno;
    uint64_t now = now_ns(), from = atomic_load(&refused_from);
    if (atomic_fetch_add(&refusals, 1) == 0)
        void_log("[one-core] cpu%d refused (%s): old masks until it is back", cpu, strerror(error));
    if (!from) { atomic_store(&refused_from, now); from = now; }
    if (now - from < (uint64_t)ONE_CORE_MOVE_MS * 1000000ull) return 0;
    for (int next = CPU_SETSIZE - 1; next >= 0; --next) {
        if (next == cpu || !CPU_ISSET(next, &one_core_cluster)) continue;
        CPU_ZERO(&mask);
        CPU_SET(next, &mask);
        if (sched_setaffinity(0, sizeof mask, &mask)) continue;
        atomic_store(&refused_from, 0);
        if (atomic_compare_exchange_strong(&one_core_cpu, &cpu, next) && atomic_fetch_add(&moves, 1) < 8)
            void_log("[one-core] cpu%d refused for %d ms: the guest moves to cpu%d", cpu, ONE_CORE_MOVE_MS, next);
        return 1;
    }
    return 0;
}

/* Android's original mask for host workers, less the guest's one core. */
static cpu_set_t native_worker_mask(void)
{
    cpu_set_t mask = native_worker_original_mask;
    int one = one_core_cpu;
    if (one >= 0 && CPU_COUNT(&mask) > 1) CPU_CLR(one, &mask);
    return mask;
}

static void big_cores_init(void)
{
    /* Capture Android's allowed mask before the first guest pin. Native
     * audio/driver pthreads otherwise inherit the guest's single prime core. */
    native_worker_original_valid = sched_getaffinity(0, sizeof native_worker_original_mask,
                                                    &native_worker_original_mask) == 0;
    const char *env = getenv("VOID_BIG_CORES");
    if (env && *env == '0') return;
    long value[CPU_SETSIZE];
    int cpus = 0, use_capacity = cpu_value(0, "cpu_capacity") > 0;
    for (; cpus < CPU_SETSIZE; ++cpus) {
        value[cpus] = use_capacity ? cpu_value(cpus, "cpu_capacity") : cpu_value(cpus, "cpufreq/cpuinfo_max_freq");
        if (value[cpus] <= 0) break;
    }
    long best = 0, worst = 0;
    for (int i = 0; i < cpus; ++i) {
        if (value[i] > best) best = value[i];
        if (!worst || value[i] < worst) worst = value[i];
    }
    const char *cores = getenv("SS_GUEST_CORES");
    one_core_init(value, cpus, cores && *cores);
    if (cpus < 2 || best == worst) return;       /* homogeneous or unknown: leave the scheduler alone */
    CPU_ZERO(&big_cores);
    int lo = -1, hi = -1;
    if (cores && sscanf(cores, "cpu%d-%d", &lo, &hi) == 2 && lo >= 0 && hi >= lo && hi < cpus) {
        for (int i = lo; i <= hi; ++i) if (value[i] > 0) { CPU_SET(i, &big_cores); ++big_cores_count; }
    }
#if SS_PARALLEL_GUEST_BUILD
    if (!big_cores_count && (!cores || !*cores) && void_parallel_guest())
        for (int i = 0; i < cpus; ++i) if (value[i] > worst) { CPU_SET(i, &big_cores); ++big_cores_count; }
#endif
    if (!big_cores_count)
        for (int i = 0; i < cpus; ++i) if (value[i] == best) { CPU_SET(i, &big_cores); ++big_cores_count; }
    char list[64] = "";
    for (int i = 0, n = 0; i < cpus && n < 56; ++i)
        if (CPU_ISSET(i, &big_cores)) n += snprintf(list + n, sizeof list - (size_t)n, "%s%d", n ? "," : "", i);
    void_log("[void] guest threads run on cpus %s (%s %ld; others %ld)", list,
        use_capacity ? "capacity" : "max frequency", best, worst);
    const char *exclusive = getenv("SS_GUEST_EXCLUSIVE");
    if (exclusive && !strcmp(exclusive, "1")) {
        pthread_t sweeper;
        pthread_attr_t attr;
        pthread_attr_init(&attr);
        pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
        int error = pthread_create(&sweeper, &attr, guest_exclusive_sweeper, NULL);
        pthread_attr_destroy(&attr);
        void_log("[excl] guest cores exclusive to guest threads: %s", error ? "thread failed" : "on");
    }
}

int void_guest_core_isset(int cpu)
{
    pthread_once(&big_cores_once, big_cores_init);
    int one = one_core_cpu;
    if (one >= 0) return cpu == one;
    return cpu >= 0 && cpu < CPU_SETSIZE && big_cores_count && CPU_ISSET(cpu, &big_cores);
}

/* The core of the one-core policy, or -1. */
int void_guest_one_core(void)
{
    pthread_once(&big_cores_once, big_cores_init);
    return one_core_cpu;
}

#if SS_PARALLEL_GUEST_BUILD
static pthread_once_t fmod_cores_once = PTHREAD_ONCE_INIT;
static cpu_set_t fmod_cores;
static void fmod_cores_init(void)
{
    pthread_once(&big_cores_once, big_cores_init);
    long values[CPU_SETSIZE], best = 0, worst = 0;
    int cpus = 0, capacity = cpu_value(0, "cpu_capacity") > 0;
    for (; cpus < CPU_SETSIZE; ++cpus) {
        values[cpus] = cpu_value(cpus, capacity ? "cpu_capacity" : "cpufreq/cpuinfo_max_freq");
        if (values[cpus] <= 0) break;
        if (values[cpus] > best) best = values[cpus];
        if (!worst || values[cpus] < worst) worst = values[cpus];
    }
    char path[1200], buf[64] = "", extra;
    snprintf(path, sizeof path, "%s/fmod-cores", void_data_dir());
    FILE *f = fopen(path, "r");
    if (f) { (void)fgets(buf, sizeof buf, f); fclose(f); }
    buf[strcspn(buf, "\r\n")] = 0;
    int lo = -1, hi = -1;
    CPU_ZERO(&fmod_cores);
    if (!strcmp(buf, "prime")) {
        for (int i = 0; i < cpus; ++i) if (values[i] == best) CPU_SET(i, &fmod_cores);
    } else if (sscanf(buf, "cpu%d-%d%c", &lo, &hi, &extra) == 2 && lo >= 0 && hi >= lo && hi < cpus) {
        for (int i = lo; i <= hi; ++i) CPU_SET(i, &fmod_cores);
    } else {
        if (big_cores_count) fmod_cores = big_cores;
        else for (int i = 0; i < cpus; ++i) if (values[i] > worst || best == worst) CPU_SET(i, &fmod_cores);
    }
    char list[CPU_SETSIZE * 5] = "";
    size_t n = 0;
    for (int i = 0; i < cpus; ++i)
        if (CPU_ISSET(i, &fmod_cores)) n += snprintf(list + n, sizeof list - n, "%s%d", n ? "," : "", i);
    void_log("[void] fmod cores %s", n ? list : "unavailable");
}
/* userdata "guest-place" (parallel mode only): which cores each guest thread may use, e.g.
 * "264-80.388-80.fmod-20.rest-70": guest thread id, fmod (the audio producer) or rest = CPU mask in hex.
 * Two threads that only ever wait for each other belong on ONE core: it stays busy, so the clock stays up, and the
 * hand-over needs no wake-up of another core. core_ctl can isolate a core (EINVAL): the thread then gets the big
 * cores and the rule is tried again every 250 ms. */
enum { PLACE_RULES = 16, PLACE_FMOD = 0x7FFFFFFE, PLACE_REST = 0x7FFFFFFF };
static struct { uint32_t id, mask; } place_rules[PLACE_RULES];
static int place_count;
static pthread_once_t place_once = PTHREAD_ONCE_INIT;
static __thread uint64_t t_placed_at;
static __thread int t_place_refused;
static void place_init(void)
{
    char path[1200], buf[256] = "";
    snprintf(path, sizeof path, "%s/guest-place", void_data_dir());
    FILE *f = fopen(path, "r");
    if (!f) return;
    (void)!fgets(buf, sizeof buf, f);
    fclose(f);
    buf[strcspn(buf, "\r\n")] = 0;
    void_log("[place] %s", buf);
    char *save = NULL;
    for (char *item = strtok_r(buf, ".", &save); item && place_count < PLACE_RULES; item = strtok_r(NULL, ".", &save)) {
        char *value = strchr(item, '-');
        if (!value) continue;
        *value++ = 0;
        uint32_t mask = (uint32_t)strtoul(value, NULL, 16);
        uint32_t id = !strcmp(item, "fmod") ? PLACE_FMOD : !strcmp(item, "rest") ? PLACE_REST : (uint32_t)strtoul(item, NULL, 10);
        if (mask && id) { place_rules[place_count].id = id; place_rules[place_count++].mask = mask; }
    }
}
static int place_apply(void)
{
    if (!void_parallel_guest() || !t_self || !*void_data_dir()) return 0;
    pthread_once(&place_once, place_init);
    uint32_t mine = machine_audio_priority ? PLACE_FMOD : t_self->id, mask = 0;
    for (int i = 0; i < place_count; ++i) {
        if (place_rules[i].id == mine) { mask = place_rules[i].mask; break; }
        if (place_rules[i].id == PLACE_REST && mine != PLACE_FMOD) mask = place_rules[i].mask;
    }
    if (!mask) return 0;
    t_placed_at = now_ns();
    cpu_set_t set;
    CPU_ZERO(&set);
    for (int cpu = 0; cpu < 32; ++cpu) if (mask >> cpu & 1) CPU_SET(cpu, &set);
    if (!sched_setaffinity(0, sizeof set, &set)) return 1;
    if (t_place_refused++ < 3) void_log("[place] thread %u mask %x refused: %s", t_self->id, mask, strerror(errno));
    if (big_cores_count) sched_setaffinity(0, sizeof big_cores, &big_cores);
    return 1;
}
static int place_due(void) { return place_count && now_ns() - t_placed_at >= 250000000ull; }
void void_fmod_affinity_apply(void)
{
    if (!void_parallel_guest() || place_apply()) return;
    pthread_once(&fmod_cores_once, fmod_cores_init);
    if (CPU_COUNT(&fmod_cores) && sched_setaffinity(0, sizeof fmod_cores, &fmod_cores))
        void_log("[void] fmod affinity failed: %s", strerror(errno));
}
#endif

static void pin_guest_thread(void)
{
    if (ss_affinity_enabled() && ((ss_affinity_enabled() != 4 && ss_affinity_enabled() != 5) || ss_affinity_policy4_ready())) {
        ss_thread_guest_role();
        static __thread int noted_policy;
        if (!noted_policy) {
            noted_policy = 1;
            extern void crashday_adpf_note_tid(int32_t);
            crashday_adpf_note_tid((int32_t)syscall(SYS_gettid));
        }
        return;
    }
    pthread_once(&big_cores_once, big_cores_init);
#if SS_PARALLEL_GUEST_BUILD
    if (place_apply()) {
        static __thread int adpf_noted;
        extern void crashday_adpf_note_tid(int32_t);
        if (!adpf_noted) { adpf_noted = 1; crashday_adpf_note_tid((int32_t)syscall(SYS_gettid)); }
        return;
    }
#endif
    if (pin_one_core()) {
        /* Audio too: on a second core it only waits for the machine, and both clocks drop. */
    } else if (machine_audio_priority) {
        /* Audio must not inherit a per-device guest-cores override. Select
         * the highest-frequency allowed cluster, including sparse CPU IDs. */
        static cpu_set_t audio_cores;
        static int audio_cores_ready;
        /* Guest creation/repinning is serialized by the existing thread lock
         * only in some callers; use a separate mutex for this cached mask. */
        static pthread_mutex_t audio_core_lock = PTHREAD_MUTEX_INITIALIZER;
        pthread_mutex_lock(&audio_core_lock);
        if (!audio_cores_ready) {
            long best = 0;
            CPU_ZERO(&audio_cores);
            for (int cpu = 0; cpu < CPU_SETSIZE; ++cpu) {
                if (native_worker_original_valid && !CPU_ISSET(cpu, &native_worker_original_mask)) continue;
                long freq = cpu_value(cpu, "cpufreq/cpuinfo_max_freq");
                if (freq <= 0 || freq < best) continue;
                if (freq > best) { CPU_ZERO(&audio_cores); best = freq; }
                CPU_SET(cpu, &audio_cores);
            }
            audio_cores_ready = 1;
            void_log("[audio] producer affinity max_khz=%ld cores=%d", best, CPU_COUNT(&audio_cores));
        }
        if (CPU_COUNT(&audio_cores)) sched_setaffinity(0, sizeof audio_cores, &audio_cores);
        else if (big_cores_count) sched_setaffinity(0, sizeof big_cores, &big_cores);
        pthread_mutex_unlock(&audio_core_lock);
    } else if (big_cores_count) sched_setaffinity(0, sizeof big_cores, &big_cores);
    static __thread int noted;
    if (!noted) {
        noted = 1;
        extern void crashday_adpf_note_tid(int32_t);
        crashday_adpf_note_tid((int32_t)syscall(SYS_gettid));
    }
}

enum { NATIVE_AFFINITY_SCOPES = 16 };
static __thread cpu_set_t native_affinity_saved[NATIVE_AFFINITY_SCOPES];
static __thread unsigned char native_affinity_valid[NATIVE_AFFINITY_SCOPES];
static __thread unsigned native_affinity_depth;

/* Private creation-only scope. Existing guest threads retain their policy;
 * newly created native workers may use Android's original allowed CPUs. */
void void_native_worker_affinity_begin(void)
{
    int saved_errno = errno;
    pthread_once(&big_cores_once, big_cores_init);
    unsigned slot = native_affinity_depth++;
    if (slot < NATIVE_AFFINITY_SCOPES) {
        native_affinity_valid[slot] = native_worker_original_valid &&
            sched_getaffinity(0, sizeof native_affinity_saved[slot], &native_affinity_saved[slot]) == 0;
        /* Never expand a mask that cannot subsequently be restored. */
        if (native_affinity_valid[slot]) {
            cpu_set_t mask = native_worker_mask();
            (void)sched_setaffinity(0, sizeof mask, &mask);
        }
    }
    errno = saved_errno;
}

void void_native_worker_affinity_end(void)
{
    int saved_errno = errno;
    if (native_affinity_depth) {
        unsigned slot = --native_affinity_depth;
        if (slot < NATIVE_AFFINITY_SCOPES && native_affinity_valid[slot]) {
            if (sched_setaffinity(0, sizeof native_affinity_saved[slot], &native_affinity_saved[slot]))
                void_log("[void] native creation affinity restore failed: %s", strerror(errno));
            native_affinity_valid[slot] = 0;
        }
    }
    errno = saved_errno;
}

/* Native worker entry only, before its user function. Lazy driver workers
 * may be born after a creation scope has ended; they need a permanent reset
 * on their own thread, with no scope stack and no parent-affinity change. */
int void_native_worker_affinity_apply(void)
{
    if (ss_affinity_enabled() && (ss_affinity_enabled() != 4 && ss_affinity_enabled() != 5)) { ss_thread_repin(); return 1; }
    int saved_errno = errno, result = 0;
    pthread_once(&big_cores_once, big_cores_init);
    cpu_set_t mask = native_worker_mask();
    if (t_self && t_self->depth > 0)
        void_log("[void] refused native-worker affinity reset on a guest machine holder");
    else if (!native_worker_original_valid)
        void_log("[void] native-worker original Android affinity is unavailable");
    else if (sched_setaffinity(0, sizeof mask, &mask))
        void_log("[void] native-worker affinity reset failed: %s", strerror(errno));
    else result = 1;
    errno = saved_errno;
    return result;
}

static void *thread_main(void *arg)
{
    void_thread *t = (void_thread *)arg;
    t_self_tls = t;
#if SS_PARALLEL_GUEST_BUILD
    tt_register(t);
#endif
    char name[16];
    snprintf(name, sizeof name, "ss-gw%u", t->id);
#if SS_PARALLEL_GUEST_BUILD
    void_log("[void] guest thread created %s start=%08X", name, t->start);
#endif
    extern int ss_prime_start(uint32_t);
    ss_thread_start(name, ss_prime_start(t->start) ? 1 : 0);
    /* This image's first engine wrapper is the Present-authenticated main264.
     * The generic 405EC0 entry alone also matches unrelated engine workers. */
    if (!(t->id == 264 && t->start == 0x00405EC0)) ss_thread_worker_nice();
    if (ss_affinity_enabled())
        void_log("[affinity] guest-role name=%s start=0x%08x param=0x%08x", name, t->start, t->param);
    pin_guest_thread();
    if (t->suspended) {
        pthread_mutex_lock(&wait_lock);
        while (t->suspended) pthread_cond_wait(&wait_cond, &wait_lock);
        pthread_mutex_unlock(&wait_lock);
    }
    void_machine_enter_guest();
    if (!setjmp(t->exit_jb)) {
        t->exit_armed = 1;
        uint32_t args[1] = { t->param };
        g_esp = t->stack_hi - 0x100;
        g_fs_base = t->tib;
        tls_thread_callbacks(2);            /* DLL_THREAD_ATTACH */
        t->exit_code = void_call_guest(t->start, 1, args, 2);
    }
    t->exit_armed = 0;
    /* ExitThread longjmps out of its thunk wrapper with the host lock held. */
    if (void_parallel_guest()) (void)void_host_release_all();
    g_esp = t->stack_hi - 0x100;
    g_fs_base = t->tib;
    tls_thread_callbacks(3);                /* DLL_THREAD_DETACH, including ExitThread */
    VLOG("[void] guest thread %u exits with %u", t->id, t->exit_code);
    void_machine_leave();
    thread_release_guest(t);
#if SS_PARALLEL_GUEST_BUILD
    tt_unregister(t);
    pthread_setspecific(tt_key, NULL);
#endif
    pthread_mutex_lock(&wait_lock);
#if SS_PARALLEL_GUEST_BUILD
    if (void_parallel_guest()) signal_note(t->object);
#endif
    t->object->signaled = 1;
    t->object->count = (int)t->exit_code;
    wait_notify(t->object);
    pthread_mutex_unlock(&wait_lock);
    /* The thread's last use of its record: the release may free it. */
    void_object *object = t->object;
    t->exited = 1;
    t_self_tls = NULL;
    void_cpu_unbind();
    void_object_release(object);
    return NULL;
}

WINAPI_EXPORT(K32, CreateThread, 6)
{
    uint32_t stack = ARG(1), start = ARG(2), param = ARG(3), flags = ARG(4), tid_out = ARG(5);
    void_thread *t = thread_new((flags & 0x10000u) ? stack : (stack > GUEST_STACK_DEFAULT ? stack : 0));
    t->start = start;
    t->param = param;
    t->guest_owned = 1;
    t->suspended = (flags & 4u) != 0;     /* CREATE_SUSPENDED */
    t->object = void_object_new(VOID_OBJ_THREAD, 0);
    t->object->data = t;
    t->object->destroy = thread_object_destroy;
    t->object->refs = 2;                  /* the handle and the running thread */
    uint32_t handle = void_handle_new(t->object);
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, HOST_STACK_SIZE);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    if (pthread_create(&t->pt, &attr, thread_main, t)) {
        pthread_attr_destroy(&attr);
        void_handle_close(handle);
        void_set_last_error(ERROR_NOT_ENOUGH_MEMORY_);
        return 0;
    }
    pthread_attr_destroy(&attr);
    if (tid_out) MEM32(tid_out) = t->id;
    VLOG("[void] CreateThread start=%08X param=%08X id=%u handle=%08X%s", start, param, t->id, handle,
        t->suspended ? " suspended" : "");
    return handle;
}

WINAPI_EXPORT(K32, ResumeThread, 1)
{
    void_object *o = void_handle_get(ARG(0), VOID_OBJ_THREAD);
    if (!o || !o->data) return 0xFFFFFFFFu;
    void_thread *t = (void_thread *)o->data;
    pthread_mutex_lock(&wait_lock);
    uint32_t previous = (uint32_t)t->suspended;
    t->suspended = 0;
    pthread_cond_broadcast(&wait_cond);
    pthread_mutex_unlock(&wait_lock);
    return previous;
}

RAW_EXPORT(K32, ExitThread)
{
    void_thread *t = void_thread_self();
    t->exit_code = ARG(0);
    if (!t->exit_armed) void_fatal("ExitThread on a thread without a guest root frame");
    void_eh_reset_thread();
    longjmp(t->exit_jb, 1);
}

RAW_EXPORT(K32, FreeLibraryAndExitThread)
{
    void_thread *t = void_thread_self();
    t->exit_code = ARG(1);
    if (!t->exit_armed) void_fatal("FreeLibraryAndExitThread on a thread without a guest root frame");
    void_eh_reset_thread();
    longjmp(t->exit_jb, 1);
}

WINAPI_EXPORT(K32, GetExitCodeThread, 2)
{
    void_object *o = void_handle_get(ARG(0), VOID_OBJ_THREAD);
    if (!o) { void_set_last_error(ERROR_INVALID_HANDLE_); return 0; }
    MEM32(ARG(1)) = o->signaled ? (uint32_t)o->count : 259u;   /* STILL_ACTIVE */
    return 1;
}

WINAPI_EXPORT(K32, TerminateThread, 2)
{
    void_log("[void] TerminateThread(%08X, %u) requested by %08X: unsupported, ignored", ARG(0), ARG(1), g_cur_func);
    return 0;
}

WINAPI_EXPORT(K32, GetThreadPriority, 1) { return 0; }
WINAPI_EXPORT(K32, SetThreadPriority, 2) { return 1; }
static int current_process_handle(uint32_t handle)
{
    return handle == 0xFFFFFFFFu || void_handle_get(handle, VOID_OBJ_PROCESS) != NULL;
}

WINAPI_EXPORT(K32, GetProcessAffinityMask, 3)
{
    if (!current_process_handle(ARG(0))) { void_set_last_error(ERROR_INVALID_HANDLE_); return 0; }
    if (!ARG(1) || !ARG(2) || !void_vm_writable(ARG(1), 4) || !void_vm_writable(ARG(2), 4)) {
        void_set_last_error(998); return 0;
    }
    pthread_once(&cpu_model_once, cpu_model_init);
    MEM32(ARG(1)) = guest_process_mask;
    MEM32(ARG(2)) = guest_system_mask;
    return 1;
}

WINAPI_EXPORT(K32, SetProcessAffinityMask, 2)
{
    uint32_t mask = ARG(1);
    if (!mask) { void_set_last_error(ERROR_INVALID_PARAMETER_); return 0; }
    if (!current_process_handle(ARG(0))) { void_set_last_error(ERROR_INVALID_HANDLE_); return 0; }
    pthread_once(&cpu_model_once, cpu_model_init);
    if (mask & ~guest_system_mask) { void_set_last_error(ERROR_INVALID_PARAMETER_); return 0; }
    pthread_mutex_lock(&threads_lock);
    guest_process_mask = mask;
    /* Native SetProcess resets every existing thread's mask, including when
     * the new process mask equals the previous value. New threads inherit it. */
    for (void_thread *thread = all_threads; thread; thread = thread->next_thread) {
        thread->affinity_mask = mask; select_virtual_cpu(thread);
    }
    pthread_mutex_unlock(&threads_lock);
    return 1;
}

WINAPI_EXPORT(K32, SetThreadAffinityMask, 2)
{
    void_object *object = void_handle_get(ARG(0), VOID_OBJ_THREAD);
    void_thread *thread = object ? object->data : NULL;
    if (!thread) { void_set_last_error(ERROR_INVALID_HANDLE_); return 0; }
    uint32_t mask = ARG(1);
    pthread_once(&cpu_model_once, cpu_model_init);
    if (!mask || (mask & ~guest_process_mask)) { void_set_last_error(ERROR_INVALID_PARAMETER_); return 0; }
    uint32_t previous = thread->affinity_mask;
    thread->affinity_mask = mask; select_virtual_cpu(thread);
    return previous;
}
WINAPI_EXPORT(K32, SetThreadIdealProcessor, 2) { return 0; }

WINAPI_EXPORT(K32, DuplicateHandle, 7)
{
    uint32_t source = ARG(1), target_out = ARG(3), options = ARG(6);
    uint32_t h;
    if (source == 0xFFFFFFFEu) {
        void_object *o = void_thread_self()->object;
        pthread_mutex_lock(&handle_lock);
        ++o->refs;
        pthread_mutex_unlock(&handle_lock);
        h = void_handle_new(o);
    } else if (source == 0xFFFFFFFFu) {
        void_object *o = void_object_new(VOID_OBJ_PROCESS, 0);
        h = void_handle_new(o);
    } else {
        h = void_handle_dup(source);
    }
    if (!h) { void_set_last_error(ERROR_INVALID_HANDLE_); return 0; }
    if (options & 1u) void_handle_close(source);   /* DUPLICATE_CLOSE_SOURCE */
    if (target_out) MEM32(target_out) = h;
    return 1;
}

WINAPI_EXPORT(K32, CloseHandle, 1)
{
    uint32_t h = ARG(0);
    if (h == 0xFFFFFFFEu || h == 0xFFFFFFFFu) return 1;
    if (!void_handle_close(h)) {
        void_set_last_error(ERROR_INVALID_HANDLE_);
        return 0;
    }
    return 1;
}

void void_threads_init(void)
{
    if (!void_parallel_guest()) recomp_yield_hook = yield_hook;
}

/* The thread that runs the game's entry point. */
void void_thread_bind_main(void)
{
    void_thread *t = void_thread_self();
    (void)t;
}

void void_thread_exit_current_for_process(void) {}
