/* copied from crashday/android/host/core.c 2026-12-05, adapted for split_second_pc */
/* Register file, dispatch, CPUID, x87 helpers and fatal diagnostics. */
#define _GNU_SOURCE
#include "host.h"
#include "crash_marker.h"
#include <dlfcn.h>
#if SS_PARALLEL_GUEST_BUILD
#include <dirent.h>
#endif
#include <errno.h>
#include <signal.h>
#include <time.h>
#include <ucontext.h>
#include <stdatomic.h>
#include <string.h>
#include <unistd.h>
#include <sys/mman.h>
#ifdef __ANDROID__
#include <android/log.h>
#include <android/api-level.h>
#include <sys/system_properties.h>
#endif


/* Explicit opt-in overrides the legacy guest/render core policies. */
#include <sched.h>
#include <pthread.h>
#include <sys/syscall.h>
#include <sys/resource.h>
#include <ctype.h>

static int ss_nice_value(const char *key, int low, int high, int *value)
{
    const char *s = getenv(key);
    if (!s || !*s) return 0;
    char *end;
    int saved_errno = errno;
    errno = 0;
    long n = strtol(s, &end, 10);
    int error = errno;
    errno = saved_errno;
    if (end == s || error || n < low || n > high) return 0;
    while (isspace((unsigned char)*end)) ++end;
    if (*end) return 0;
    *value = (int)n;
    return 1;
}

static void ss_nice_apply(int value)
{
    int saved_errno = errno;
    pid_t tid = (pid_t)syscall(SYS_gettid);
    char name[16] = "";
    pthread_getname_np(pthread_self(), name, sizeof name);
    errno = 0;
    int rc = setpriority(PRIO_PROCESS, tid, value), error = errno;
    errno = 0;
    int actual = getpriority(PRIO_PROCESS, tid), read_error = errno;
    void_log("[prio] tid=%ld name=%s nice=%d rc=%d errno=%d actual=%d read_errno=%d",
             (long)tid, name, value, rc, error, actual, read_error);
    errno = saved_errno;
}

static int ss_main_original_nice, ss_main_nice_active;
void ss_thread_worker_nice(void)
{
    int value;
    if (ss_nice_value("SS_WORKER_NICE", 0, 19, &value)) ss_nice_apply(value);
    else if (__atomic_load_n(&ss_main_nice_active, __ATOMIC_ACQUIRE))
        ss_nice_apply(ss_main_original_nice); /* Undo inherited main boost. */
}

void ss_thread_audio_nice(void)
{
    int value, saved_errno = errno;
    /* The producer is created by a guest worker. worker-nice must not leak
     * into native audio (or the AudioTrack subsequently created by it). */
    if (ss_nice_value("SS_WORKER_NICE", 0, 19, &value) &&
        __atomic_load_n(&ss_main_nice_active, __ATOMIC_ACQUIRE)) {
        errno = 0;
        int actual = getpriority(PRIO_PROCESS, (pid_t)syscall(SYS_gettid));
        if (!errno && actual != ss_main_original_nice) ss_nice_apply(ss_main_original_nice);
    }
    errno = saved_errno;
}
static int ss_affinity_mode;
static int ss_policy4_ready;
int ss_affinity_policy4_ready(void) { return __atomic_load_n(&ss_policy4_ready, __ATOMIC_ACQUIRE); }
static cpu_set_t ss_fast, ss_next, ss_combined, ss_original;
/* Role 3 is the policy-5 FMOD producer; it shares the main prime mask. */
static __thread int ss_role = -1;
static __thread int ss_affinity_noted;
static __thread int ss_applied_mode, ss_applied_role = -1;
int ss_affinity_enabled(void) { return __atomic_load_n(&ss_affinity_mode, __ATOMIC_ACQUIRE); }
/* Policies 4/5 use allowed CPUs and capacity tiers, falling back to max frequency
 * only when capacity data is incomplete. With one big tier, reserve its first
 * CPU and share the remaining big CPUs; never demote workers to LITTLE cores. */
static void ss_affinity_configure4(int mode)
{
    long value[CPU_SETSIZE], best = 0, next = 0, worst = 0;
    int capacity = 1;
    for (int pass = 0; pass < 2; ++pass) {
        int valid = 1;
        best = next = worst = 0;
        for (int cpu = 0; cpu < CPU_SETSIZE; ++cpu) {
            if (!CPU_ISSET(cpu, &ss_original)) continue;
            char path[128];
            snprintf(path, sizeof path, "/sys/devices/system/cpu/cpu%d/%s", cpu,
                     capacity ? "cpu_capacity" : "cpufreq/cpuinfo_max_freq");
            FILE *f = fopen(path, "r");
            int ok = f ? fscanf(f, "%ld", &value[cpu]) : 0;
            if (f) fclose(f);
            if (ok != 1 || value[cpu] <= 0) { valid = 0; break; }
            if (!worst || value[cpu] < worst) worst = value[cpu];
            if (value[cpu] > best) { next = best; best = value[cpu]; }
            else if (value[cpu] < best && value[cpu] > next) next = value[cpu];
        }
        if (valid && best) break;
        if (pass) return;
        capacity = 0;
    }
    CPU_ZERO(&ss_fast); CPU_ZERO(&ss_next);
    for (int cpu = 0; cpu < CPU_SETSIZE; ++cpu) {
        if (!CPU_ISSET(cpu, &ss_original)) continue;
        if (value[cpu] == best) CPU_SET(cpu, &ss_fast);
        if (next > worst && value[cpu] == next) CPU_SET(cpu, &ss_next);
    }
    if (!CPU_COUNT(&ss_next)) {
        int prime = -1;
        for (int cpu = 0; cpu < CPU_SETSIZE; ++cpu) {
            if (!CPU_ISSET(cpu, &ss_fast)) continue;
            if (prime < 0) prime = cpu;
            else CPU_SET(cpu, &ss_next);
        }
        if (!CPU_COUNT(&ss_next)) return; /* Keep policy 0 on unsplittable topology. */
        CPU_ZERO(&ss_fast); CPU_SET(prime, &ss_fast);
    }
    __atomic_store_n(&ss_affinity_mode, mode, __ATOMIC_RELEASE);
}
void ss_affinity_configure(void)
{
    const char *flag = getenv("SS_AFFINITY");
    int mode = flag && !strcmp(flag, "1") ? 1 : flag && !strcmp(flag, "2") ? 2 : flag && !strcmp(flag, "3") ? 3 : flag && !strcmp(flag, "4") ? 4 : flag && !strcmp(flag, "5") ? 5 : 0;
    if (!mode) return;
    if (sched_getaffinity(0, sizeof ss_original, &ss_original)) return;
    if (mode == 4 || mode == 5) { ss_affinity_configure4(mode); return; }
    long count = sysconf(_SC_NPROCESSORS_CONF), freq[CPU_SETSIZE], best = 0, next = 0;
    if (count < 2 || count > CPU_SETSIZE) return;
    for (int cpu = 0; cpu < count; ++cpu) {
        char path[128];
        snprintf(path, sizeof path, "/sys/devices/system/cpu/cpu%d/cpufreq/cpuinfo_max_freq", cpu);
        FILE *f = fopen(path, "r");
        if (!f) return;
        int ok = fscanf(f, "%ld", &freq[cpu]);
        fclose(f);
        if (ok != 1 || freq[cpu] <= 0) return;
        if (freq[cpu] > best) { next = best; best = freq[cpu]; }
        else if (freq[cpu] < best && freq[cpu] > next) next = freq[cpu];
    }
    if (!next) return;
    CPU_ZERO(&ss_fast); CPU_ZERO(&ss_next); CPU_ZERO(&ss_combined);
    for (int cpu = 0; cpu < count; ++cpu) {
        if (freq[cpu] == best) CPU_SET(cpu, &ss_fast);
        if (freq[cpu] == next) CPU_SET(cpu, &ss_next);
        if (freq[cpu] == best || freq[cpu] == next) CPU_SET(cpu, &ss_combined);
    }
    __atomic_store_n(&ss_affinity_mode, mode, __ATOMIC_RELEASE);
}
void ss_thread_repin(void)
{
    int mode = ss_affinity_enabled();
    if ((mode == 4 || mode == 5) && (!ss_affinity_policy4_ready() || ss_role == 2)) return;
    if (!mode || ss_role < 0 || (mode != 4 && mode != 5 && ss_applied_mode == mode && ss_applied_role == ss_role)) return; /* Never change system-owned callbacks. */
    ss_applied_mode = mode; ss_applied_role = ss_role;
    const cpu_set_t *mask = (mode == 4 || mode == 5) ? (ss_role == 1 || (mode == 5 && ss_role == 3) ? &ss_fast : &ss_next) : mode == 3 && (ss_role == 1 || ss_role == 2) ? &ss_original : ss_role == 1 ? (mode == 1 ? &ss_fast : &ss_combined) :
        ss_role == 2 && mode == 2 ? &ss_combined : &ss_next;
    int result = sched_setaffinity((pid_t)syscall(SYS_gettid), sizeof *mask, mask);
    if ((mode != 4 && mode != 5) || !ss_affinity_noted) {
        ss_affinity_noted = 1;
        char name[16] = "", list[CPU_SETSIZE * 5] = "";
        pthread_getname_np(pthread_self(), name, sizeof name);
        size_t used = 0;
        for (int cpu = 0; cpu < CPU_SETSIZE; ++cpu)
            if (CPU_ISSET(cpu, mask)) used += snprintf(list + used, sizeof list - used, "%s%d", used ? "," : "", cpu);
        if (mode == 4 || mode == 5)
            void_log("[affinity] policy=%d name=%s tid=%ld mask={%s} result=%d errno=%d", mode, name,
                     (long)syscall(SYS_gettid), list, result, result ? errno : 0);
        else void_log("[affinity] name=%s tid=%ld mask={%s} result=%d errno=%d", name,
                 (long)syscall(SYS_gettid), list, result, result ? errno : 0);
    }
}
/* userdata "prime-starts" (SS_PRIME_STARTS, hex guest start VAs, comma separated, e.g. "00674240"): such guest
 * threads take role 1 (the main thread's fast mask under affinity policy 4/5), e.g. the Havok step worker that the
 * main thread waits for each frame under parallel-guest. */
int ss_prime_start(uint32_t start)
{
    const char *s = getenv("SS_PRIME_STARTS");
    while (s && *s) {
        char *end;
        unsigned long v = strtoul(s, &end, 16);
        if (end == s) break;
        if ((uint32_t)v == start) return 1;
        s = *end ? end + 1 : end;
    }
    return 0;
}

void ss_thread_start(const char *name, int role)
{
    pthread_setname_np(pthread_self(), name);
    ss_role = role;
    ss_thread_repin();
}

/* A native UI/timer caller that acquires the machine is also a contender.
 * Register without renaming Android-owned threads; don't leave it outside the
 * opt-in policy while it can hold up the presenting guest. */
void ss_thread_guest_role(void)
{
    if (ss_role < 0) ss_role = 0;
    ss_thread_repin();
}

/* Present is an authenticated game-loop observation, unlike the generic
 * 405EC0 CreateThread trampoline shared by engine workers. One role transition,
 * no per-frame syscalls. Restore the original Android mask for mode 3 so an
 * inherited worker mask cannot accidentally pin a critical thread. */
void ss_thread_present_role(void)
{
    static __thread int identified;
    if (identified) return;
    identified = 1;
    char name[16] = "";
    pthread_getname_np(pthread_self(), name, sizeof name);
    void_log("[affinity] main-role source=Present name=%s tid=%ld previous_role=%d",
             name, (long)syscall(SYS_gettid), ss_role);
    int nice_value, worker_value;
    int main_nice = ss_nice_value("SS_MAIN_NICE", -20, 0, &nice_value);
    if (main_nice || ss_nice_value("SS_WORKER_NICE", 0, 19, &worker_value)) {
        errno = 0;
        ss_main_original_nice = getpriority(PRIO_PROCESS, (pid_t)syscall(SYS_gettid));
        if (!errno) {
            __atomic_store_n(&ss_main_nice_active, 1, __ATOMIC_RELEASE);
            if (main_nice) ss_nice_apply(nice_value);
        }
    }
    ss_role = 1;
    if (ss_affinity_enabled() == 4 || ss_affinity_enabled() == 5) __atomic_store_n(&ss_policy4_ready, 1, __ATOMIC_RELEASE);
    ss_thread_repin();
}

/* ------------------------------------------------------------ register file */
/* Registers are per thread (struct recomp_cpu, recomp_types.h). */
#if defined(VOID_CPU_GLOBAL)
VOID_HIDDEN struct recomp_cpu void_cpu_global = {
    .c_fpu_cw = 0x027F, .c_fpu_tw = 0xFFFF, .c_mxcsr = 0x1F80, .c_fpu_cmp = 1,
    .c_fp_round_mask = ~0ull, .c_fp_store_mask = ~0ull, .c_fp_sp = VOID_CPU_X87_SLOTS / 2,
};
#elif defined(__aarch64__)
VOID_HIDDEN __attribute__((used)) uint64_t void_cpu_tls_offset = 16;
__attribute__((constructor(101))) static void cpu_tls_model_init(void)
{
#ifdef __ANDROID__
    if (android_get_device_api_level() < 29) void_cpu_tls_offset = 64;
#endif
}
#else
__thread VOID_HIDDEN struct recomp_cpu *void_cpu_tls;
#endif
void void_cpu_init(struct recomp_cpu *c)
{
    memset(c, 0, sizeof *c);
    c->c_fpu_cw = 0x027F; c->c_fpu_tw = 0xFFFF; c->c_mxcsr = 0x1F80; c->c_fpu_cmp = 1;
    c->c_fp_round_mask = ~0ull; c->c_fp_store_mask = ~0ull;   /* of 0x027F (fp_cw_masks) */
    c->c_fp_sp = VOID_CPU_X87_SLOTS / 2;
}
VOID_HIDDEN uint16_t g_seg_cs, g_seg_ds, g_seg_es, g_seg_fs, g_seg_gs, g_seg_ss;
VOID_HIDDEN uint32_t g_gs_base, g_es_base;
VOID_HIDDEN ptrdiff_t g_mem_base = (ptrdiff_t)VOID_GUEST_BASE;
VOID_HIDDEN uint32_t g_icall_trace[ICALL_TRACE_SIZE], g_icall_from[ICALL_TRACE_SIZE];
VOID_HIDDEN uint32_t g_icall_trace_idx, g_icall_count;
VOID_HIDDEN void (*recomp_yield_hook)(void);
#if defined(VOID_CPU_TLS) && defined(__aarch64__)
/* RECOMP_BACKEDGE in the lifted code (recomp_types.h): the hand-over to another guest thread in the middle of a loop whose
 * guest registers may be in host registers. Saves every register that a C function may change, keeps the CPU struct. The struct
 * need not be up to date meanwhile: it belongs to this thread, yield_hook (threads.c) only saves it, waits and loads it, runs no
 * guest code, and the host has no function that looks at the registers of another thread. */
VOID_HIDDEN __attribute__((used)) void recomp_backedge_run(void)
{
    struct recomp_cpu *cpu = void_cpu(), saved = *cpu;
    recomp_yield_hook();
    *cpu = saved;
}
__asm__(".text\n.p2align 2\n.globl recomp_backedge_quiet\n.hidden recomp_backedge_quiet\n.type recomp_backedge_quiet, %function\n"
    "recomp_backedge_quiet:\n sub sp, sp, #672\n stp x29, x30, [sp]\n mov x29, sp\n"
    " stp x0, x1, [sp, #16]\n stp x2, x3, [sp, #32]\n stp x4, x5, [sp, #48]\n stp x6, x7, [sp, #64]\n"
    " stp x8, x9, [sp, #80]\n stp x10, x11, [sp, #96]\n stp x12, x13, [sp, #112]\n stp x14, x15, [sp, #128]\n str x18, [sp, #144]\n"
    " stp q0, q1, [sp, #160]\n stp q2, q3, [sp, #192]\n stp q4, q5, [sp, #224]\n stp q6, q7, [sp, #256]\n"
    " stp q8, q9, [sp, #288]\n stp q10, q11, [sp, #320]\n stp q12, q13, [sp, #352]\n stp q14, q15, [sp, #384]\n"
    " stp q16, q17, [sp, #416]\n stp q18, q19, [sp, #448]\n stp q20, q21, [sp, #480]\n stp q22, q23, [sp, #512]\n"
    " stp q24, q25, [sp, #544]\n stp q26, q27, [sp, #576]\n stp q28, q29, [sp, #608]\n stp q30, q31, [sp, #640]\n"
    " bl recomp_backedge_run\n"
    " ldp x0, x1, [sp, #16]\n ldp x2, x3, [sp, #32]\n ldp x4, x5, [sp, #48]\n ldp x6, x7, [sp, #64]\n"
    " ldp x8, x9, [sp, #80]\n ldp x10, x11, [sp, #96]\n ldp x12, x13, [sp, #112]\n ldp x14, x15, [sp, #128]\n ldr x18, [sp, #144]\n"
    " ldp q0, q1, [sp, #160]\n ldp q2, q3, [sp, #192]\n ldp q4, q5, [sp, #224]\n ldp q6, q7, [sp, #256]\n"
    " ldp q8, q9, [sp, #288]\n ldp q10, q11, [sp, #320]\n ldp q12, q13, [sp, #352]\n ldp q14, q15, [sp, #384]\n"
    " ldp q16, q17, [sp, #416]\n ldp q18, q19, [sp, #448]\n ldp q20, q21, [sp, #480]\n ldp q22, q23, [sp, #512]\n"
    " ldp q24, q25, [sp, #544]\n ldp q26, q27, [sp, #576]\n ldp q28, q29, [sp, #608]\n ldp q30, q31, [sp, #640]\n"
    " ldp x29, x30, [sp]\n add sp, sp, #672\n ret\n.size recomp_backedge_quiet, .-recomp_backedge_quiet\n");
#endif
#define VOID_ENTER_RING 1024
VOID_HIDDEN uint32_t g_enter_trace[VOID_ENTER_RING];
VOID_HIDDEN uint32_t g_enter_idx;

int void_verbose;

void void_regs_save(void_regs *r)
{
    r->eax = g_eax; r->ecx = g_ecx; r->edx = g_edx; r->ebx = g_ebx;
    r->esp = g_esp; r->ebp = g_ebp; r->esi = g_esi; r->edi = g_edi;
    r->fs = g_fs_base; r->cur = g_cur_func;
    r->flag_k = g_flag_k; r->flag_a = g_flag_a; r->flag_b = g_flag_b; r->flag_cf = g_flag_cf;
    memcpy(r->st, g_st, sizeof g_st);
    memcpy(r->st_i64, g_st_i64, sizeof g_st_i64);
    r->fp_top = g_fp_top; r->fpu_cmp = void_fpu_cmp; r->fpu_cw = g_fpu_cw;
    r->fpu_sw = g_fpu_sw; r->fpu_tw = g_fpu_tw; r->fpu_top_bias = g_fpu_top_bias;
    r->fpu_cs = g_fpu_cs; r->fpu_ds = g_fpu_ds; r->fpu_opcode = g_fpu_opcode;
    r->fpu_ip = g_fpu_ip; r->fpu_op = g_fpu_op;
    r->fp_round_mask = g_fp_round_mask; r->fp_store_mask = g_fp_store_mask;
    memcpy(r->mm, g_mm, sizeof g_mm);
    memcpy(r->xmm, g_xmm, sizeof g_xmm);
    r->mxcsr = g_mxcsr;
    r->eh_frames = g_eh_frames; r->eh_obj = g_eh_obj; r->eh_info = g_eh_info;
    r->backedges = g_backedges;
}

void void_regs_load(const void_regs *r)
{
    g_eax = r->eax; g_ecx = r->ecx; g_edx = r->edx; g_ebx = r->ebx;
    g_esp = r->esp; g_ebp = r->ebp; g_esi = r->esi; g_edi = r->edi;
    g_fs_base = r->fs; g_cur_func = r->cur;
    g_flag_k = r->flag_k; g_flag_a = r->flag_a; g_flag_b = r->flag_b; g_flag_cf = r->flag_cf;
    memcpy(g_st, r->st, sizeof g_st);
    memcpy(g_st_i64, r->st_i64, sizeof g_st_i64);
    g_fp_top = r->fp_top; void_fpu_cmp = r->fpu_cmp; g_fpu_cw = r->fpu_cw;
    g_fpu_sw = r->fpu_sw; g_fpu_tw = r->fpu_tw; g_fpu_top_bias = r->fpu_top_bias;
    g_fpu_cs = r->fpu_cs; g_fpu_ds = r->fpu_ds; g_fpu_opcode = r->fpu_opcode;
    g_fpu_ip = r->fpu_ip; g_fpu_op = r->fpu_op;
    g_fp_round_mask = r->fp_round_mask; g_fp_store_mask = r->fp_store_mask;
    memcpy(g_mm, r->mm, sizeof g_mm);
    memcpy(g_xmm, r->xmm, sizeof g_xmm);
    g_mxcsr = r->mxcsr;
    g_eh_frames = (recomp_ehframe_t *)r->eh_frames; g_eh_obj = r->eh_obj; g_eh_info = r->eh_info;
    g_backedges = r->backedges;
}

static void fpu_store_m80(uint32_t out, double value)
{
    uint64_t bits, mantissa = 0;
    memcpy(&bits, &value, sizeof bits);
    unsigned sign = bits >> 63;
    int exponent = 0;
    if (isnan(value)) {
        exponent = 0x7FFF;
        mantissa = UINT64_C(0xC000000000000000) | (bits & UINT64_C(0x000FFFFFFFFFFFFF));
    } else if (isinf(value)) {
        exponent = 0x7FFF;
        mantissa = UINT64_C(0x8000000000000000);
    } else if (value != 0.0) {
        int power;
        double fraction = frexp(fabs(value), &power);
        exponent = power - 1 + 16383;
        if (exponent > 0) mantissa = (uint64_t)ldexp(fraction, 64);
        else {
            mantissa = (uint64_t)ldexp(fabs(value), 16383);
            exponent = 0;
        }
    }
    MEM64(out) = mantissa;
    MEM16(out + 8) = (uint16_t)((sign << 15) | exponent);
}

static double fpu_load_m80(uint32_t address)
{
    uint64_t mantissa = MEM64(address);
    unsigned encoded = MEM16(address + 8), exponent = encoded & 0x7FFF;
    double value;
    if (!mantissa) value = 0.0;
    else if (exponent == 0x7FFF) {
        if (mantissa == UINT64_C(0x8000000000000000)) value = INFINITY;
        else return NAN;
    } else value = ldexp((double)mantissa, (int)exponent - 16383 - 63);
    return encoded & 0x8000 ? -value : value;
}

static uint16_t fpu_status_now(void)
{
    unsigned top = (8 - g_fp_top) & 7, condition;
    if (void_fpu_cmp >= 0x10000) condition = (unsigned)void_fpu_cmp & 0x4700;
    else if (void_fpu_cmp == 2) condition = 0x4500;
    else if (void_fpu_cmp < 0) condition = 0x0100;
    else if (void_fpu_cmp == 0) condition = 0x4000;
    else condition = 0;
    return (uint16_t)((g_fpu_sw & 0x807Fu) | (top << 11) | condition);
}

int void_fpu_save32(uint32_t address)
{
    if (!address || (uint64_t)address + 108 > UINT64_C(0x100000000) || !void_vm_writable(address, 108)) return 0;
    memset(GPTR(address), 0, 108);
    MEM16(address) = g_fpu_cw;
    MEM16(address + 4) = fpu_status_now();
    MEM16(address + 8) = 0;
    for (unsigned i = 0; i < 8; ++i) {
        unsigned tag = i >= (unsigned)g_fp_top ? 3 : (isnan(g_st[i]) || isinf(g_st[i]) || g_st[i] == 0.0) ? 1 : 0;
        if (void_verbose) void_log("[fpu] save register=%u top=%d value=%g tag=%u", i, g_fp_top, g_st[i], tag);
        MEM16(address + 8) |= (uint16_t)(tag << (2 * i));
    }
    MEM32(address + 12) = g_fpu_ip;
    MEM16(address + 16) = g_fpu_cs;
    MEM16(address + 18) = g_fpu_opcode;
    MEM32(address + 20) = g_fpu_op;
    MEM16(address + 24) = g_fpu_ds;
    for (unsigned i = 0; i < 8; ++i) fpu_store_m80(address + 28 + i * 10, g_st[i]);
    g_fpu_cw = 0x037F;
    fp_cw_masks(g_fpu_cw);
    g_fp_top = 0;
    g_fpu_sw = 0;
    g_fpu_tw = 0xFFFF;
    g_fpu_top_bias = 0;
    g_fpu_ip = g_fpu_op = 0;
    g_fpu_cs = g_fpu_ds = g_fpu_opcode = 0;
    void_fpu_cmp = 1;
    return 1;
}

int void_fpu_restore32(uint32_t address)
{
    if (!address || (uint64_t)address + 108 > UINT64_C(0x100000000) || !void_vm_readable(address, 108)) return 0;
    g_fpu_cw = MEM16(address);
    fp_cw_masks(g_fpu_cw);
    g_fpu_sw = MEM16(address + 4);
    g_fpu_tw = MEM16(address + 8);
    g_fpu_ip = MEM32(address + 12);
    g_fpu_cs = MEM16(address + 16);
    g_fpu_opcode = MEM16(address + 18);
    g_fpu_op = MEM32(address + 20);
    g_fpu_ds = MEM16(address + 24);
    unsigned top = (g_fpu_sw >> 11) & 7;
    g_fp_top = (8 - top) & 7;
    if (!g_fp_top && g_fpu_tw != 0xFFFF) g_fp_top = 8;
    g_fpu_top_bias = (top + (unsigned)g_fp_top) & 7;
#ifdef RECOMP_X87_WINDOW
    g_fp_sp = RECOMP_X87_SLOTS / 2;
#endif
    memset(g_st, 0, sizeof g_st);
    memset(g_st_i64, 0, sizeof g_st_i64);
    for (unsigned i = 0; i < 8; ++i) {
        double value = fpu_load_m80(address + 28 + i * 10);
        g_st[i] = value;
        if (isfinite(value) && trunc(value) == value && value >= -9223372036854775808.0 && value < 9223372036854775808.0)
            g_st_i64[i] = (int64_t)value;
    }
    unsigned condition = g_fpu_sw & 0x4700;
    void_fpu_cmp = (condition & 0x0400) && !(condition & 0x4500) ? 1 :
        condition == 0x4500 ? 2 : condition == 0x4000 ? 0 : condition == 0x0100 ? -1 : 1;
    return 1;
}

int void_lift32_span(uintptr_t memory, unsigned bytes, unsigned write, uint32_t pc)
{
    uintptr_t offset = memory - (uintptr_t)ADDR(0);
    if (offset > UINT32_MAX || (uint64_t)offset + bytes > UINT64_C(0x100000000) ||
        (write ? !void_vm_writable((uint32_t)offset, bytes) :
                 !void_vm_readable((uint32_t)offset, bytes))) {
        void_lift_trap(pc, "x87 environment requires a complete readable/writable image");
        return 0;
    }
    return 1;
}

/* --------------------------------------------------------------- logging */
/* Session bytes are queued in a fixed ring and written off the caller. stderr and logcat stay synchronous.
 * The writer waits on a condition while idle and, once data is pending, batches for up to 20 ms. Flush,
 * rotation, close and a full ring drain on the caller so accepted bytes stay ordered. head/tail are monotonic
 * and are not zeroed when the file is reopened. */
static pthread_mutex_t log_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t log_drain_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t log_wake_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t log_wake = PTHREAD_COND_INITIALIZER;
static FILE *log_file;
enum { LOG_LIMIT = 16 * 1024 * 1024, LOG_STARTUP = 64 * 1024 };
#define LOG_RING_SIZE (1u << 20)
#define LOG_BATCH_NS 20000000L
static char log_path[1024], log_startup[LOG_STARTUP], log_ring[LOG_RING_SIZE];
static size_t log_bytes, log_startup_bytes;
static uint64_t log_ring_head, log_ring_tail;
static int log_fd = -1;
static int log_writer_alive, log_writer_stop, log_sync_fallback;
static pthread_t log_writer_thread;
/* Set by on_signal before it logs. Per thread, so a handler bypasses mutexes it interrupted. */
static __thread volatile sig_atomic_t log_in_signal;

extern int void_native_worker_affinity_apply(void);

#ifndef CLOCK_REALTIME
#define CLOCK_REALTIME 0
#endif

static sig_atomic_t log_signal_enter(void)
{
    sig_atomic_t previous = log_in_signal;
    log_in_signal = 1;
    return previous;
}

static void log_signal_leave(sig_atomic_t previous)
{
    log_in_signal = previous;
}

static int log_os_write(int fd, const char *buf, size_t n)
{
    if (fd < 0 || !n) return 0;
#if defined(_WIN32)
    return _write(fd, buf, (unsigned)n);
#else
    return (int)write(fd, buf, n);
#endif
}

/* Bytes actually transferred. Zero, a hard error, or a stuck EINTR stops the call. */
static size_t log_write_all(int fd, const char *data, size_t length, int *fail)
{
    size_t off = 0;
    int eintr = 0;
    *fail = 0;
    while (off < length) {
        int n = log_os_write(fd, data + off, length - off);
        if (n > 0) { off += (size_t)n; eintr = 0; continue; }
        if (n < 0 && errno == EINTR && ++eintr <= 8) continue;
        *fail = 1;
        break;
    }
    return off;
}

static size_t log_fwrite_all(FILE *f, const char *data, size_t length, int *fail)
{
    size_t off = 0;
    int eintr = 0;
    *fail = 0;
    while (off < length) {
        size_t n = fwrite(data + off, 1, length - off, f);
        if (n > 0) { off += n; eintr = 0; continue; }
        if (errno == EINTR && ++eintr <= 8) { clearerr(f); continue; }
        *fail = 1;
        break;
    }
    return off;
}

static void log_publish_file(FILE *f)
{
    int fd = -1;
    log_file = f;
    if (f) {
#if defined(_WIN32)
        fd = _fileno(f);
#else
        fd = fileno(f);
#endif
    }
    __atomic_store_n(&log_fd, fd, __ATOMIC_RELEASE);
}

/* drain_lock held. Does not rewind tail. A failed write leaves the unsent suffix queued. */
static void log_drain_locked(void)
{
    FILE *f = log_file;
    uint64_t head = __atomic_load_n(&log_ring_head, __ATOMIC_ACQUIRE);
    uint64_t tail = __atomic_load_n(&log_ring_tail, __ATOMIC_RELAXED);
    while (tail < head) {
        size_t at = (size_t)(tail % LOG_RING_SIZE);
        size_t n = (size_t)(head - tail);
        int fail = 0;
        size_t wrote;
        if (n > LOG_RING_SIZE - at) n = LOG_RING_SIZE - at;
        if (!f) { tail += n; __atomic_store_n(&log_ring_tail, tail, __ATOMIC_RELEASE); continue; }
        wrote = log_fwrite_all(f, log_ring + at, n, &fail);
        if (wrote) {
            tail += wrote;
            __atomic_store_n(&log_ring_tail, tail, __ATOMIC_RELEASE);
        }
        if (fail || wrote != n) break;
        head = __atomic_load_n(&log_ring_head, __ATOMIC_ACQUIRE);
    }
    if (f) fflush(f);
}

/* Lock-free snapshot for a handler that interrupted the logger. The writer's tail is not stored. */
static void log_drain_from_signal(int fd)
{
    uint64_t head = __atomic_load_n(&log_ring_head, __ATOMIC_ACQUIRE);
    uint64_t tail = __atomic_load_n(&log_ring_tail, __ATOMIC_ACQUIRE);
    if (fd < 0 || tail > head || head - tail > LOG_RING_SIZE) return;
    while (tail < head) {
        size_t at = (size_t)(tail % LOG_RING_SIZE), n = (size_t)(head - tail);
        int fail = 0;
        size_t wrote;
        if (n > LOG_RING_SIZE - at) n = LOG_RING_SIZE - at;
        wrote = log_write_all(fd, log_ring + at, n, &fail);
        tail += wrote;
        if (fail || wrote != n) break;
    }
}

static void log_wake_writer(void)
{
    pthread_mutex_lock(&log_wake_lock);
    pthread_cond_signal(&log_wake);
    pthread_mutex_unlock(&log_wake_lock);
}

static void *log_writer(void *unused)
{
    ss_thread_start("ss-log", 0);
    (void)unused;
    (void)void_native_worker_affinity_apply();
    for (;;) {
        int stop, pending;
        uint64_t before, after;
        pthread_mutex_lock(&log_wake_lock);
        while (!log_writer_stop &&
               __atomic_load_n(&log_ring_tail, __ATOMIC_ACQUIRE) ==
               __atomic_load_n(&log_ring_head, __ATOMIC_ACQUIRE))
            pthread_cond_wait(&log_wake, &log_wake_lock);
        stop = log_writer_stop;
        pending = __atomic_load_n(&log_ring_tail, __ATOMIC_ACQUIRE) !=
                  __atomic_load_n(&log_ring_head, __ATOMIC_ACQUIRE);
        if (pending && !stop) {
            struct timespec ts;
            clock_gettime(CLOCK_REALTIME, &ts);
            ts.tv_nsec += LOG_BATCH_NS;
            if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
            pthread_cond_timedwait(&log_wake, &log_wake_lock, &ts);
            stop = log_writer_stop;
        }
        pthread_mutex_unlock(&log_wake_lock);
        /* The logger can start before userdata flags are loaded. */
        if (ss_affinity_enabled() && !ss_affinity_noted) ss_thread_repin();
        pthread_mutex_lock(&log_drain_lock);
        before = __atomic_load_n(&log_ring_tail, __ATOMIC_RELAXED);
        log_drain_locked();
        after = __atomic_load_n(&log_ring_tail, __ATOMIC_RELAXED);
        pthread_mutex_unlock(&log_drain_lock);
        if (stop) break;
        if (before == after &&
            __atomic_load_n(&log_ring_tail, __ATOMIC_ACQUIRE) !=
            __atomic_load_n(&log_ring_head, __ATOMIC_ACQUIRE)) {
            uint64_t h = __atomic_load_n(&log_ring_head, __ATOMIC_ACQUIRE);
            uint64_t t = __atomic_load_n(&log_ring_tail, __ATOMIC_ACQUIRE);
            pthread_mutex_lock(&log_wake_lock);
            while (!log_writer_stop &&
                   __atomic_load_n(&log_ring_head, __ATOMIC_ACQUIRE) == h &&
                   __atomic_load_n(&log_ring_tail, __ATOMIC_ACQUIRE) == t)
                pthread_cond_wait(&log_wake, &log_wake_lock);
            pthread_mutex_unlock(&log_wake_lock);
        }
    }
    return NULL;
}

static void log_writer_ensure(void)
{
    if (log_writer_alive || log_sync_fallback) return;
    log_writer_alive = 1;
    if (pthread_create(&log_writer_thread, NULL, log_writer, NULL) != 0) {
        log_writer_alive = 0;
        log_sync_fallback = 1;
    }
}

/* log_lock held, drain_lock not held. The writer does not take log_lock, so the join can. */
static void log_writer_join(void)
{
    if (!log_writer_alive) return;
    pthread_mutex_lock(&log_wake_lock);
    log_writer_stop = 1;
    pthread_cond_signal(&log_wake);
    pthread_mutex_unlock(&log_wake_lock);
    pthread_join(log_writer_thread, NULL);
    log_writer_alive = 0;
    log_writer_stop = 0;
}

static void log_write_sync(const char *line, size_t length)
{
    int fail = 0;
    size_t n;
    pthread_mutex_lock(&log_drain_lock);
    n = log_fwrite_all(log_file, line, length, &fail);
    if (!fail && n == length) log_fwrite_all(log_file, "\n", 1, &fail);
    if (log_file) fflush(log_file);
    pthread_mutex_unlock(&log_drain_lock);
}

static void log_queue_line(const char *line, size_t length)
{
    size_t need = length + 1;
    uint64_t head;
    if (!log_file) return;
    log_writer_ensure();
    if (log_sync_fallback) { log_write_sync(line, length); return; }
    for (;;) {
        uint64_t tail = __atomic_load_n(&log_ring_tail, __ATOMIC_ACQUIRE);
        uint64_t before;
        head = __atomic_load_n(&log_ring_head, __ATOMIC_RELAXED);
        if (head + need - tail <= LOG_RING_SIZE) break;
        before = tail;
        pthread_mutex_lock(&log_drain_lock);
        log_drain_locked();
        pthread_mutex_unlock(&log_drain_lock);
        if (__atomic_load_n(&log_ring_tail, __ATOMIC_ACQUIRE) == before) return;
    }
    head = __atomic_load_n(&log_ring_head, __ATOMIC_RELAXED);
    for (size_t i = 0; i < need; ++i)
        log_ring[(head + i) % LOG_RING_SIZE] = i < length ? line[i] : '\n';
    __atomic_store_n(&log_ring_head, head + need, __ATOMIC_RELEASE);
    log_wake_writer();
}

static void log_rotate(void)
{
    char tail[sizeof log_path + 8];
    FILE *old;
    pthread_mutex_lock(&log_drain_lock);
    log_drain_locked();
    /* Unwritable residue must not leak into the file opened below. */
    __atomic_store_n(&log_ring_tail, __atomic_load_n(&log_ring_head, __ATOMIC_ACQUIRE), __ATOMIC_RELEASE);
    snprintf(tail, sizeof tail, "%s.tail", log_path);
    old = log_file;
    log_publish_file(NULL);
    if (old) fclose(old);
    /* Keep the prior chunk if reopening fails; stderr/logcat remain available. */
    if (rename(log_path, tail) != 0) { pthread_mutex_unlock(&log_drain_lock); return; }
    log_publish_file(fopen(log_path, "w"));
    if (!log_file) { pthread_mutex_unlock(&log_drain_lock); return; }
    setvbuf(log_file, NULL, _IOLBF, 0);
    {
        int fail = 0;
        const char marker[] = "[log] earlier session lines rotated to .log.tail\n";
        log_fwrite_all(log_file, log_startup, log_startup_bytes, &fail);
        log_fwrite_all(log_file, marker, sizeof marker - 1, &fail);
        log_bytes = log_startup_bytes + sizeof marker - 1;
        fflush(log_file);
    }
    pthread_mutex_unlock(&log_drain_lock);
}

void void_log_open(const char *path)
{
    FILE *old;
    pthread_mutex_lock(&log_lock);
    log_writer_join();
    pthread_mutex_lock(&log_drain_lock);
    log_drain_locked();
    __atomic_store_n(&log_ring_tail, __atomic_load_n(&log_ring_head, __ATOMIC_ACQUIRE), __ATOMIC_RELEASE);
    old = log_file;
    log_publish_file(NULL);
    if (old) fclose(old);
    log_bytes = log_startup_bytes = 0;
    log_path[0] = 0;
    if (path && strlen(path) < sizeof log_path) {
        strcpy(log_path, path);
        log_publish_file(fopen(path, "w"));
    }
    if (log_file) setvbuf(log_file, NULL, _IOLBF, 0);
    pthread_mutex_unlock(&log_drain_lock);
    pthread_mutex_unlock(&log_lock);
#ifdef __ANDROID__
    char model[PROP_VALUE_MAX] = {0}, release[PROP_VALUE_MAX] = {0}, sdk[PROP_VALUE_MAX] = {0}, soc[PROP_VALUE_MAX] = {0};
    __system_property_get("ro.product.model", model);
    __system_property_get("ro.build.version.release", release);
    __system_property_get("ro.build.version.sdk", sdk);
    __system_property_get("ro.soc.model", soc);
    const char *version = getenv("PORT_VERSION_NAME"), *code = getenv("PORT_VERSION_CODE");
    void_log("[platform] model=%s android=%s api=%s soc=%s abi=arm64-v8a page=%ld version=%s code=%s",
        model, release, sdk, soc, sysconf(_SC_PAGESIZE), version ? version : "unknown", code ? code : "unknown");
#endif
}

static void log_signal_line(const char *line, size_t bytes)
{
    int fd, fail = 0;
    fprintf(stderr, "%s\n", line);
#ifdef __ANDROID__
    __android_log_write(ANDROID_LOG_INFO, "SplitSecond", line);
#endif
    fd = __atomic_load_n(&log_fd, __ATOMIC_ACQUIRE);
    if (fd < 0) return;
    if (log_write_all(fd, line, bytes, &fail) == bytes && !fail) log_write_all(fd, "\n", 1, &fail);
}

static void log_va(const char *fmt, va_list ap)
{
    char line[2048];
    size_t bytes;
    vsnprintf(line, sizeof line, fmt, ap);
    bytes = strlen(line);
    if (log_in_signal) { log_signal_line(line, bytes); return; }
    pthread_mutex_lock(&log_lock);
    fprintf(stderr, "%s\n", line);
    if (log_file && log_bytes + bytes + 1 > LOG_LIMIT) log_rotate();
    if (log_file) {
        log_bytes += bytes + 1;
        if (log_startup_bytes + bytes + 1 <= sizeof log_startup) {
            memcpy(log_startup + log_startup_bytes, line, bytes);
            log_startup_bytes += bytes;
            log_startup[log_startup_bytes++] = '\n';
        }
        log_queue_line(line, bytes);
    }
#ifdef __ANDROID__
    __android_log_write(ANDROID_LOG_INFO, "SplitSecond", line);
#endif
    pthread_mutex_unlock(&log_lock);
}

void void_log(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    log_va(fmt, ap);
    va_end(ap);
}

void void_log_flush(void)
{
    if (log_in_signal) {
        fflush(stderr);
        log_drain_from_signal(__atomic_load_n(&log_fd, __ATOMIC_ACQUIRE));
        return;
    }
    pthread_mutex_lock(&log_lock);
    fflush(stderr);
    pthread_mutex_lock(&log_drain_lock);
    log_drain_locked();
    if (log_file) fflush(log_file);
    pthread_mutex_unlock(&log_drain_lock);
    pthread_mutex_unlock(&log_lock);
}

/* ------------------------------------------------------------- dispatch */
typedef struct { uint32_t va; void_fn fn; } slot_t;
static slot_t *table;
static uint32_t table_mask, table_used;
static uint32_t image_lo[64], image_hi[64];
static int image_count;

static inline uint32_t hash_va(uint32_t va) { return (va * 0x9E3779B1u) >> 7; }

static void table_grow(void)
{
    uint32_t capacity = table ? (table_mask + 1) * 2 : 1u << 18;
    slot_t *old = table;
    uint32_t old_capacity = table ? table_mask + 1 : 0;
    table = (slot_t *)calloc(capacity, sizeof *table);
    if (!table) void_fatal("dispatch table allocation failed");
    table_mask = capacity - 1;
    table_used = 0;
    for (uint32_t i = 0; i < old_capacity; ++i)
        if (old[i].va) void_dispatch_add(old[i].va, old[i].fn);
    free(old);
}

/* A direct-mapped cache in front of the table for void_resolve. Indirect
 * calls (C++ virtual calls above all) hit the same few thousand targets over
 * and over, and the table (megabytes) misses the data cache on nearly every
 * probe. An entry {va, fn} is read with one LDP and written with one STP on a
 * 16-byte aligned slot (single-copy atomic with FEAT_LSE2, Armv8.4+), so guest
 * threads resolving in parallel (parallel-guest) never pair a VA with another
 * thread's target. */
#if SS_PARALLEL_GUEST_BUILD
#define RESOLVE_CACHE_BITS 13
/* Cores before Armv8.4 (Cortex-A73) may tear that pair: a thread then calls the previous owner of the slot
 * (seen on the GALILEO3: call 005728F0 ran 00942860). One 64-bit word is atomic everywhere: the VA in the
 * upper half, the function's distance from the cache itself in the lower half. Functions further away than
 * +-2 GB are not cached. */
static _Atomic uint64_t resolve_cache[1u << RESOLVE_CACHE_BITS];
/* Functions and thunks start at multiples of 16, so the next bits serve as well as a multiplication (collisions of the
 * functions of a race profile: 14 % either way) and cost one instruction. */
static inline uint32_t resolve_slot(uint32_t va) { return va >> 4 & ((1u << RESOLVE_CACHE_BITS) - 1); }
/* An empty slot holds a VA that belongs to another slot, so void_resolve needs no test for VA 0 or an empty entry. */
static inline uint64_t resolve_empty(uint32_t slot) { return slot ? 0 : (uint64_t)0x10u << 32; }
static inline void_fn resolve_cache_get(uint32_t slot, uint32_t va)
{
    uint64_t e = atomic_load_explicit(&resolve_cache[slot], memory_order_relaxed);
    return (uint32_t)(e >> 32) == va ? (void_fn)((uintptr_t)resolve_cache + (intptr_t)(int32_t)(uint32_t)e) : NULL;
}
static inline void resolve_cache_put(uint32_t slot, uint32_t va, void_fn fn)
{
    intptr_t d = (intptr_t)((uintptr_t)fn - (uintptr_t)resolve_cache);
    int fits = fn && d == (int32_t)d;
    atomic_store_explicit(&resolve_cache[slot], fits ? (uint64_t)va << 32 | (uint32_t)d : resolve_empty(slot), memory_order_relaxed);
}
#else
#define RESOLVE_CACHE_BITS 12
typedef struct __attribute__((aligned(16))) { uint64_t va; void_fn fn; } resolve_entry;
static resolve_entry resolve_cache[1u << RESOLVE_CACHE_BITS];
static inline void_fn resolve_cache_get(uint32_t slot, uint32_t va)
{
#if defined(__aarch64__)
    uint64_t key, fn;
    __asm__ volatile("ldp %0, %1, %2" : "=r"(key), "=r"(fn) : "Q"(resolve_cache[slot]));
    return key == va ? (void_fn)(uintptr_t)fn : NULL;
#else
    return resolve_cache[slot].va == va ? resolve_cache[slot].fn : NULL;
#endif
}
static inline void resolve_cache_put(uint32_t slot, uint32_t va, void_fn fn)
{
#if defined(__aarch64__)
    __asm__ volatile("stp %1, %2, %0" : "=Q"(resolve_cache[slot]) : "r"((uint64_t)va), "r"((uint64_t)(uintptr_t)fn));
#else
    resolve_cache[slot].fn = fn;
    resolve_cache[slot].va = va;
#endif
}
static inline uint32_t resolve_slot(uint32_t va) { return (va * 0x9E3779B1u) >> (32 - RESOLVE_CACHE_BITS); }
#endif

void void_dispatch_add(uint32_t va, void_fn fn)
{
    if (!va) void_fatal("dispatch: VA 0 cannot be registered");
    resolve_cache_put(resolve_slot(va), 0, NULL);   /* a re-registered VA must not keep its old target */
    if (!table || (table_used + 1) * 2 > table_mask + 1) table_grow();
    for (uint32_t i = hash_va(va) & table_mask;; i = (i + 1) & table_mask) {
        if (table[i].va == va) { table[i].fn = fn; return; }
        if (!table[i].va) { table[i].va = va; table[i].fn = fn; ++table_used; return; }
    }
}

void_fn void_dispatch_find(uint32_t va)
{
    if (!va || !table) return NULL;
    for (uint32_t i = hash_va(va) & table_mask;; i = (i + 1) & table_mask) {
        if (table[i].va == va) return table[i].fn;
        if (!table[i].va) return NULL;
    }
}

void void_dispatch_image(uint32_t lo, uint32_t hi)
{
    if (image_count < 64) { image_lo[image_count] = lo; image_hi[image_count] = hi; ++image_count; }
}

static int in_image(uint32_t va)
{
    for (int i = 0; i < image_count; ++i) if (va >= image_lo[i] && va < image_hi[i]) return 1;
    return 0;
}

void void_dispatch_init(void)
{
    resolve_cache_put(0, 0, NULL);
    for (uint32_t i = 0; i < recomp_dispatch_count; ++i) {
        if (i && recomp_dispatch_table[i].address <= recomp_dispatch_table[i - 1].address)
            void_fatal("dispatch table not strictly sorted at %u", i);
        void_dispatch_add(recomp_dispatch_table[i].address, recomp_dispatch_table[i].func);
    }
    void_log("[void] dispatch: %u lifted entries", recomp_dispatch_count);
}

/* Synthetic VAs. Each thunk owns 16 bytes of a reserved, inaccessible range,
 * so a stray data access through one faults instead of reading garbage. */
#define MAX_THUNKS ((GUEST_THUNK_LIMIT - GUEST_THUNK_BASE) / 16u)
static const char **thunk_names;
static uint32_t thunk_count;

/* parallel-guest (P3 slice B). Userdata flag "parallel-guest" -> SS_PARALLEL_GUEST=1, honoured only in a
 * VOID_CPU_TLS build: every import/COM thunk then runs under one recursive host lock, so guest threads can
 * run lifted code concurrently while host state stays serialized. Flag off: thunks register unchanged. */
#if SS_PARALLEL_GUEST_BUILD
#include "host_lock.h"
static uint32_t host_word __attribute__((aligned(64)));
static pthread_mutex_t host_mutex = PTHREAD_MUTEX_INITIALIZER;
/* Option host-lean=0 (SS_HOST_LEAN): the pthread mutex and the traced thunk wrapper as before. Fixed before
 * void_parallel_guest() gives its first answer, and everyone asks that before the first lock, so the kind of the lock
 * never changes while it is held. */
static int host_lean = 1;
#define HOST_TRY() (host_lean ? host_word_try(&host_word) : !pthread_mutex_trylock(&host_mutex))
#define HOST_WAIT() do { if (host_lean) host_word_wait(&host_word); else pthread_mutex_lock(&host_mutex); } while (0)
#define HOST_WORD_FREE() do { if (__builtin_expect(host_word_release(&host_word), 0)) host_word_wake(&host_word); } while (0)
#define HOST_FREE() do { if (host_lean) HOST_WORD_FREE(); else pthread_mutex_unlock(&host_mutex); } while (0)
#else
static pthread_mutex_t host_mutex = PTHREAD_MUTEX_INITIALIZER;
#define HOST_TRY() (!pthread_mutex_trylock(&host_mutex))
#define HOST_WAIT() ((void)pthread_mutex_lock(&host_mutex))
#define HOST_FREE() ((void)pthread_mutex_unlock(&host_mutex))
#endif
#if SS_PARALLEL_GUEST_BUILD && defined(__aarch64__)
/* Guest host state follows the CPU struct; native threads use the TLS copy.
 * Native services may enter before any guest bind; an empty slot uses host TLS. */
struct void_host_state { uint32_t depth; const char *site; };
static __thread struct void_host_state host_state_tls;
/* Out of line: the compiler takes the address of a TLS variable early, so `cpu ? ... : &host_state_tls` called the
 * TLS emulation (about 55 instructions) at every use, bound thread or not. */
static __attribute__((noinline)) struct void_host_state *host_state_unbound(void) { return &host_state_tls; }
static inline struct void_host_state *host_state(void)
{
    struct recomp_cpu *cpu = void_cpu();
    if (__builtin_expect(cpu != NULL, 1)) return (struct void_host_state *)(cpu + 1);
    return host_state_unbound();
}
void void_host_state_bind(void *state) { *(struct void_host_state *)state = host_state_tls; host_state_tls = (struct void_host_state){0}; }
void void_host_state_unbind(void *state) { host_state_tls = *(struct void_host_state *)state; }
#define host_depth (host_state()->depth)
#define trace_site (host_state()->site)
#else
static __thread uint32_t host_depth;
#endif
static int parallel_guest = -1;

#if SS_PARALLEL_GUEST_BUILD && defined(VOID_CPU_TLS)
static pthread_once_t parallel_guest_once = PTHREAD_ONCE_INIT;
static void parallel_guest_init(void)
{
    const char *env = getenv("SS_PARALLEL_GUEST");   /* on unless the player switched it off */
    const char *lean = getenv("SS_HOST_LEAN");
    host_lean = !(lean && *lean == '0');
    __atomic_store_n(&parallel_guest, !(env && *env == '0'), __ATOMIC_RELEASE);
    void_log("[parallel-guest] %s", parallel_guest ? "on" : "off");
    if (!host_lean) void_log("[parallel-guest] host-lean=0: old host lock, thunks and waits");
}
#endif
#if SS_PARALLEL_GUEST_BUILD
/* 1: parallel mode and not host-lean=0: also the short wait paths and the long idle wait of the job workers (threads.c). */
int void_host_lean(void) { return void_parallel_guest() && host_lean; }
#endif
int void_parallel_guest(void)
{
#if SS_PARALLEL_GUEST_BUILD && defined(VOID_CPU_TLS)
    /* Written once, with host_lean before it: acquire makes that choice visible with the answer. */
    int known = __atomic_load_n(&parallel_guest, __ATOMIC_ACQUIRE);
    if (__builtin_expect(known >= 0, 1)) return known;
    pthread_once(&parallel_guest_once, parallel_guest_init);
#else
    if (__builtin_expect(parallel_guest < 0, 0)) {
        const char *env = getenv("SS_PARALLEL_GUEST");
        int want = env && *env == '1';
#ifdef VOID_CPU_TLS
        parallel_guest = want;
#else
        if (want) void_log("[parallel-guest] ignored: needs a VOID_CPU_TLS build");
        parallel_guest = 0;
#endif
        void_log("[parallel-guest] %s", parallel_guest ? "on" : "off");
    }
#endif
    return parallel_guest;
}

#if SS_PARALLEL_GUEST_BUILD
/* Fixed-size, lock-free diagnostic table; entries are never recycled. */
typedef struct { _Atomic uintptr_t key; const char *site; char thread[16]; _Atomic uint64_t acq, cont, wait, hold; } trace_row;
static trace_row trace_rows[8192];
static int trace_full = 1;
static int d3d_census_enabled;
int wait_attr_enabled = 0;
static int thunk_diag = 1;   /* any of these is on: every thunk takes the traced path; set before the first wrapped thunk exists */
static void trace_config_init(void) {
    trace_full = 0;
    char path[1024], buf[32];
    snprintf(path, sizeof path, "%s/d3d-census", void_data_dir());
    FILE *census_file = fopen(path, "r");
    if (census_file) { if (fgets(buf, sizeof buf, census_file)) d3d_census_enabled = atoi(buf) == 1; fclose(census_file); }
    snprintf(path, sizeof path, "%s/wait-attr", void_data_dir());
    FILE *attr_file = fopen(path, "r");
    if (attr_file) { if (fgets(buf, sizeof buf, attr_file)) { char *end; long value = strtol(buf, &end, 10); if (end != buf && value == 1) wait_attr_enabled = 1; } fclose(attr_file); }
    snprintf(path, sizeof path, "%s/lock-trace-full", void_data_dir());
    FILE *f = fopen(path, "r");
    if (f) { if (fgets(buf, sizeof buf, f)) trace_full = atoi(buf) == 1; fclose(f); }
    thunk_diag = !host_lean || trace_full || d3d_census_enabled || wait_attr_enabled;
    void_log("[void] lock trace %s", trace_full ? "full" : "fast");
}
static pthread_once_t trace_config_once = PTHREAD_ONCE_INIT;
static _Atomic uint64_t trace_dropped;
#ifndef trace_site
static __thread const char *trace_site;
#endif
static __thread trace_row *trace_held;
static __thread uint64_t trace_hold_start;
static uint64_t trace_now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000000000ull + t.tv_nsec; }
const char *void_trace_site(const char *site) { const char *old = trace_site; trace_site = site; return old; }
static trace_row *trace_get(const char *site) {
    static __thread uintptr_t thread_key;
    if (!thread_key) thread_key = (uintptr_t)pthread_self();
    if (!site) site = "host_lock";
    uintptr_t key = ((uintptr_t)site ^ (thread_key * 0x9e3779b1u)) | 1;
    for (unsigned i = 0; i < 32; ++i) {
        trace_row *r = &trace_rows[(key + i) & 8191]; uintptr_t empty = 0;
        if (atomic_compare_exchange_strong_explicit(&r->key, &empty, 2, memory_order_acq_rel, memory_order_acquire)) {
            r->site = site; pthread_getname_np(pthread_self(), r->thread, sizeof r->thread);
            atomic_store_explicit(&r->key, key, memory_order_release);
            return r;
        }
        if (empty == key && r->site == site) return r;
    }
    atomic_fetch_add_explicit(&trace_dropped, 1, memory_order_relaxed);
    return NULL;
}
void *void_trace_acquired(const char *site, uint64_t wait, int contended) {
    trace_row *r=trace_get(site);
    if (r) { atomic_fetch_add_explicit(&r->acq,1,memory_order_relaxed); atomic_fetch_add_explicit(&r->cont,contended,memory_order_relaxed); atomic_fetch_add_explicit(&r->wait,wait,memory_order_relaxed); }
    return r;
}
void void_trace_held(void *row, uint64_t hold) {
    trace_row *r=row; if (r) atomic_fetch_add_explicit(&r->hold,hold,memory_order_relaxed);
}
void void_trace_dump(void) {
    typedef struct { trace_row *r; uint64_t a,c,w,h; } snap;
    snap top[25] = {{0}};
    for (unsigned i=0;i<8192;i++) {
        trace_row *r=&trace_rows[i];
        uintptr_t key = atomic_load_explicit(&r->key, memory_order_acquire);
        if (key == 0 || key == 2) continue;
        uint64_t a=atomic_exchange_explicit(&r->acq,0,memory_order_relaxed);
        uint64_t c=atomic_exchange_explicit(&r->cont,0,memory_order_relaxed);
        uint64_t w=atomic_exchange_explicit(&r->wait,0,memory_order_relaxed);
        uint64_t h=atomic_exchange_explicit(&r->hold,0,memory_order_relaxed);
        if (!a && !h) continue;
        for (int j=0;j<25;j++) if (!top[j].r || w>top[j].w) {
            for (int k=24;k>j;k--) top[k]=top[k-1];
            top[j]=(snap){r,a,c,w,h}; break;
        }
    }
    uint64_t dropped = atomic_exchange_explicit(&trace_dropped, 0, memory_order_relaxed);
    if (dropped) void_log("[lock-trace] dropped=%llu", (unsigned long long)dropped);
    for (int j=0;j<25 && top[j].r;j++) void_log("[lock-trace] site=%s thread=%s acq=%.3f cont=%.3f wait_ms=%.6f hold_ms=%.6f", top[j].r->site, top[j].r->thread, top[j].a/300.0, top[j].c/300.0, top[j].w/300e6, top[j].h/300e6);
}
static void trace_end_hold(void) {
    if (!trace_full) return;   /* trace_held is TLS, and only the full trace sets it */
    if (trace_held) atomic_fetch_add_explicit(&trace_held->hold,trace_now()-trace_hold_start,memory_order_relaxed);
    trace_held=NULL;
}
#endif

static _Atomic uint64_t host_lock_contended, host_lock_wait_ns;
static uint64_t host_lock_now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

#if SS_PARALLEL_GUEST_BUILD
static __attribute__((noinline)) void host_lock_contended_at(const char *site)
{
    uint64_t start = trace_now();
    HOST_WAIT();
    uint64_t wait = trace_now() - start;
    extern void void_thread_trace_lock_wait(uint64_t);
    void_thread_trace_lock_wait(wait);
    void_trace_acquired(site, wait, 1);
    atomic_fetch_add_explicit(&host_lock_contended, 1, memory_order_relaxed);
    atomic_fetch_add_explicit(&host_lock_wait_ns, wait, memory_order_relaxed);
}
#endif

static __attribute__((noinline)) void host_lock_traced(void)
{
#if SS_PARALLEL_GUEST_BUILD
    if (!trace_full) {
        if (host_depth++ == 0 && __builtin_expect(!HOST_TRY(), 0)) host_lock_contended_at(trace_site);
        return;
    }
    trace_row *r = trace_get(trace_site);
    if (host_depth++ == 0) {
        uint64_t start = trace_now();
        int contended = !HOST_TRY();
        if (contended) HOST_WAIT();
        uint64_t end = trace_now();
        extern void void_thread_trace_lock_wait(uint64_t);
        if (contended) void_thread_trace_lock_wait(end - start);
        if (r) {
            atomic_fetch_add_explicit(&r->acq, 1, memory_order_relaxed);
            if (contended) { atomic_fetch_add_explicit(&r->cont, 1, memory_order_relaxed); atomic_fetch_add_explicit(&r->wait, end-start, memory_order_relaxed); }
        }
        if (contended) { atomic_fetch_add_explicit(&host_lock_contended,1,memory_order_relaxed); atomic_fetch_add_explicit(&host_lock_wait_ns,end-start,memory_order_relaxed); }
        trace_held=r; trace_hold_start=end;
    } else if (r) {
        atomic_fetch_add_explicit(&r->acq, 1, memory_order_relaxed);
    }
#else
    if (host_depth++ == 0 && !HOST_TRY()) {
        uint64_t start = host_lock_now_ns();
        HOST_WAIT();
        atomic_fetch_add_explicit(&host_lock_contended, 1, memory_order_relaxed);
        atomic_fetch_add_explicit(&host_lock_wait_ns, host_lock_now_ns() - start, memory_order_relaxed);
    }
#endif
}

/* Several thousand pairs per race frame come from the native kernels: as in tw_call, no diagnostics, no frame to set up. */
void void_host_lock(void)
{
#if SS_PARALLEL_GUEST_BUILD && defined(__aarch64__)
    struct recomp_cpu *cpu = void_cpu();
    if (__builtin_expect(!thunk_diag && cpu, 1)) {
        struct void_host_state *state = (struct void_host_state *)(cpu + 1);
        if (state->depth++ == 0 && __builtin_expect(!host_word_try(&host_word), 0)) host_lock_contended_at(state->site);
        return;
    }
#endif
    host_lock_traced();
}

/* For the report of a hang: 0 free, 1 held, 2 held and a thread may sleep on it. */
int void_host_lock_word(void)
{
#if SS_PARALLEL_GUEST_BUILD
    return (int)__atomic_load_n(&host_word, __ATOMIC_RELAXED);
#else
    return -1;
#endif
}

/* Contended host-lock acquisitions and their total wait since the last call (all threads). */
void void_host_lock_report(uint64_t *contended, uint64_t *wait_ns)
{
    *contended = atomic_exchange_explicit(&host_lock_contended, 0, memory_order_relaxed);
    *wait_ns = atomic_exchange_explicit(&host_lock_wait_ns, 0, memory_order_relaxed);
}

static __attribute__((noinline)) void host_unlock_traced(void)
{
#if SS_PARALLEL_GUEST_BUILD
    if (--host_depth == 0) { trace_end_hold(); HOST_FREE(); }
#else
    if (--host_depth == 0) HOST_FREE();
#endif
}

void void_host_unlock(void)
{
#if SS_PARALLEL_GUEST_BUILD && defined(__aarch64__)
    struct recomp_cpu *cpu = void_cpu();
    if (__builtin_expect(!thunk_diag && cpu, 1)) {
        struct void_host_state *state = (struct void_host_state *)(cpu + 1);
        if (--state->depth == 0) HOST_WORD_FREE();
        return;
    }
#endif
    host_unlock_traced();
}

/* For void_blocking_begin/end (slice C): drop the lock entirely around a blocking wait, then restore. */
uint32_t void_host_release_all(void)
{
    uint32_t depth = host_depth;
#if SS_PARALLEL_GUEST_BUILD
    if (depth) { trace_end_hold(); host_depth = 0; HOST_FREE(); }
#else
    if (depth) { host_depth = 0; HOST_FREE(); }
#endif
    return depth;
}

void void_host_restore(uint32_t depth)
{
#if SS_PARALLEL_GUEST_BUILD
    if (depth) { void_host_lock(); host_depth = depth; }
#else
    if (depth) { HOST_WAIT(); host_depth = depth; }
#endif
}

#if SS_PARALLEL_GUEST_BUILD
void presenter_diagnostics(void)
{
    static int initialized, core = -1, done;
    static uint64_t start, last_try, last_census, last_sys;
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    uint64_t now = (uint64_t)ts.tv_sec * 1000000000ull + ts.tv_nsec;
    if (wait_attr_enabled) { extern void void_wait_attr_tick(uint64_t); void_wait_attr_tick(now); }
    if (!initialized) {
        char path[1024], buf[64], *end;
        snprintf(path, sizeof path, "%s/presenter-core", void_data_dir());
        FILE *f = fopen(path, "r");
        if (f) { if (fgets(buf, sizeof buf, f)) { long n = strtol(buf, &end, 10); if (end != buf && n >= 0 && n < CPU_SETSIZE) core = (int)n; } fclose(f); }
        start = now; initialized = 1;
    }
    if (core >= 0 && !done && (!last_try || now - last_try >= 1000000000ull)) {
        cpu_set_t mask; CPU_ZERO(&mask); CPU_SET(core, &mask);
        int rc = sched_setaffinity(0, sizeof mask, &mask) ? errno : 0;
        void_log("[void] presenter core %d rc=%d", core, rc);
        last_try = now;
        if (rc != EINVAL || now - start >= 60000000000ull) done = 1;
    }
    if (d3d_census_enabled && (!last_census || now - last_census >= 5000000000ull)) {
        extern void void_d3d_census_dump(void); void_d3d_census_dump(); last_census = now;
    }
    if (!last_sys || now - last_sys >= 10000000000ull) {
        const char *dir = "/sys/devices/system/cpu/cpu7/core_ctl";
        char path[512], buf[256];
        FILE *f = fopen("/sys/devices/system/cpu/cpu7/online", "r");
        if (f) { if (fgets(buf, sizeof buf, f)) { buf[strcspn(buf, "\r\n")] = 0; void_log("[void] cpu7 online=%s", buf); } fclose(f); }
        DIR *d = opendir(dir); struct dirent *e;
        if (d) { while ((e = readdir(d))) {
            if (e->d_name[0] == '.') continue;
            snprintf(path, sizeof path, "%s/%s", dir, e->d_name);
            f = fopen(path, "r");
            if (f) { if (fgets(buf, sizeof buf, f)) { buf[strcspn(buf, "\r\n")] = 0; void_log("[void] cpu7 core_ctl/%s=%s", e->d_name, buf); } fclose(f); }
        } closedir(d); }
        last_sys = now;
    }
}
#endif

#define TW_POOL 4096u
static void_fn thunk_real[TW_POOL];
static uint32_t tw_used;
#if SS_PARALLEL_GUEST_BUILD
static const char *tw_names[TW_POOL];
static unsigned char tw_is_d3d[TW_POOL], tw_is_wait[TW_POOL];
#define TW_WAIT_POOL 128u
static uint32_t tw_wait_index[TW_WAIT_POOL], tw_wait_used;
__thread void *wait_caller;
extern void void_d3d_census_call(const char *);
static __attribute__((noinline)) void tw_traced(uint32_t n)
{
    const char *old = void_trace_site(tw_names[n]);
    void_host_lock();
    if (d3d_census_enabled && tw_is_d3d[n]) void_d3d_census_call(tw_names[n]);
    thunk_real[n]();
    void_host_unlock();
    void_trace_site(old);
}
/* A race frame makes tens of thousands of these calls (D3D setters above all): one register read finds the depth, and
 * the site is only named when the lock is contended. void_blocking_begin inside the call may drop the lock and restore
 * the depth, as before. */
static inline __attribute__((always_inline)) void tw_call(uint32_t n)
{
#if defined(__aarch64__)
    struct recomp_cpu *cpu = void_cpu();
    if (__builtin_expect(!thunk_diag && cpu, 1)) {
        struct void_host_state *state = (struct void_host_state *)(cpu + 1);
        if (state->depth++ == 0 && __builtin_expect(!host_word_try(&host_word), 0)) host_lock_contended_at(tw_names[n]);
        thunk_real[n]();
        if (--state->depth == 0) HOST_WORD_FREE();
        return;
    }
#endif
    tw_traced(n);
}
#define TW_FN(i) static void tw_##i(void) { tw_call(0x##i); }
#define TW_WAIT_FN(i) static void tww_##i(void) { uint32_t n = tw_wait_index[0x##i]; const char *old = void_trace_site(tw_names[n]); void_host_lock(); if (wait_attr_enabled) { void *prev = wait_caller; wait_caller = __builtin_return_address(0); thunk_real[n](); wait_caller = prev; } else thunk_real[n](); void_host_unlock(); void_trace_site(old); }
#define TW_WAIT_PTR(i) tww_##i,
#else
#define TW_FN(i) static void tw_##i(void) { void_host_lock(); thunk_real[0x##i](); void_host_unlock(); }
#endif
#define TW_PTR(i) tw_##i,
#define TW_D16(M, x, y) M(x##y##0) M(x##y##1) M(x##y##2) M(x##y##3) M(x##y##4) M(x##y##5) M(x##y##6) M(x##y##7) \
    M(x##y##8) M(x##y##9) M(x##y##a) M(x##y##b) M(x##y##c) M(x##y##d) M(x##y##e) M(x##y##f)
#define TW_D256(M, x) TW_D16(M, x, 0) TW_D16(M, x, 1) TW_D16(M, x, 2) TW_D16(M, x, 3) TW_D16(M, x, 4) \
    TW_D16(M, x, 5) TW_D16(M, x, 6) TW_D16(M, x, 7) TW_D16(M, x, 8) TW_D16(M, x, 9) TW_D16(M, x, a) \
    TW_D16(M, x, b) TW_D16(M, x, c) TW_D16(M, x, d) TW_D16(M, x, e) TW_D16(M, x, f)
#define TW_D4096(M) TW_D256(M, 0) TW_D256(M, 1) TW_D256(M, 2) TW_D256(M, 3) TW_D256(M, 4) TW_D256(M, 5) \
    TW_D256(M, 6) TW_D256(M, 7) TW_D256(M, 8) TW_D256(M, 9) TW_D256(M, a) TW_D256(M, b) TW_D256(M, c) \
    TW_D256(M, d) TW_D256(M, e) TW_D256(M, f)
TW_D4096(TW_FN)
static const void_fn tw_pool[TW_POOL] = { TW_D4096(TW_PTR) };
#if SS_PARALLEL_GUEST_BUILD
#define TW_D128(M) TW_D16(M, 0, 0) TW_D16(M, 0, 1) TW_D16(M, 0, 2) TW_D16(M, 0, 3) TW_D16(M, 0, 4) TW_D16(M, 0, 5) TW_D16(M, 0, 6) TW_D16(M, 0, 7)
TW_D128(TW_WAIT_FN)
static const void_fn tw_wait_pool[TW_WAIT_POOL] = { TW_D128(TW_WAIT_PTR) };
#endif

/* Host calls that are thread-safe on their own (atomics, per-thread state, clocks): no host lock. */
static int thunk_nolock(const char *name)
{
    static const char *const nolock[] = {
        "InterlockedIncrement", "InterlockedDecrement", "InterlockedExchange", "InterlockedExchangeAdd",
        "InterlockedCompareExchange", "InterlockedPushEntrySList", "InterlockedPopEntrySList",
        "InterlockedFlushSList", "QueryDepthSList", "TlsGetValue", "TlsSetValue", "GetCurrentThreadId",
        "GetLastError", "SetLastError", "QueryPerformanceCounter",
#if SS_PARALLEL_GUEST_BUILD
        /* Their own locks cover them: handle_lock, wait_lock and the owner word of the section (threads.c). */
        "EnterCriticalSection", "LeaveCriticalSection", "TryEnterCriticalSection",
        "WaitForSingleObject", "WaitForSingleObjectEx", "WaitForMultipleObjects",
        "ReleaseSemaphore", "ReleaseMutex", "SetEvent", "ResetEvent",
#endif
    };
    if (!name) return 0;
    const char *base = name;
    for (const char *c = name; *c; ++c) if (*c == '!' || *c == ':' || *c == '.') base = c + 1;
#if SS_PARALLEL_GUEST_BUILD
    /* Sleep touches the calling thread only; under the host lock it took that lock twice, just to give it up while asleep. */
    if (void_host_lean() && (!strcmp(base, "Sleep") || !strcmp(base, "SleepEx"))) return 1;
#endif
    for (size_t i = 0; i < sizeof nolock / sizeof *nolock; ++i) if (!strcmp(base, nolock[i])) return 1;
    return 0;
}

uint32_t void_thunk(void_fn fn, const char *name)
{
    if (!thunk_names) thunk_names = (const char **)calloc(MAX_THUNKS, sizeof *thunk_names);
    if (thunk_count >= MAX_THUNKS) void_fatal("thunk space exhausted");
    uint32_t va = GUEST_THUNK_BASE + 16u * thunk_count;
    thunk_names[thunk_count++] = name;
    if (void_parallel_guest() && !thunk_nolock(name)) {
        if (tw_used >= TW_POOL) void_fatal("parallel-guest: thunk wrapper pool (%u) exhausted", TW_POOL);
#if SS_PARALLEL_GUEST_BUILD
        pthread_once(&trace_config_once, trace_config_init);
        tw_names[tw_used] = name;
        tw_is_d3d[tw_used] = name && !strncmp(name, "IDirect3D", 9) && strncmp(name, "IDirect3D9#", 11);
        tw_is_wait[tw_used] = name && (strstr(name, "WaitForSingleObject") || strstr(name, "WaitForMultipleObjects") || strstr(name, "MsgWaitForMultipleObjects") || strstr(name, "SignalObjectAndWait") || strstr(name, "EnterCriticalSection") || strstr(name, "Sleep"));
#endif
        thunk_real[tw_used] = fn;
#if SS_PARALLEL_GUEST_BUILD
        if (tw_is_wait[tw_used]) {
            if (tw_wait_used >= TW_WAIT_POOL) void_fatal("parallel-guest: wait thunk pool exhausted");
            tw_wait_index[tw_wait_used] = tw_used++;
            fn = tw_wait_pool[tw_wait_used++];
        } else fn = tw_pool[tw_used++];
#else
        fn = tw_pool[tw_used++];
#endif
    }
    void_dispatch_add(va, fn);
    return va;
}

const char *void_thunk_name(uint32_t va)
{
    if (va < GUEST_THUNK_BASE || va >= GUEST_THUNK_BASE + 16u * thunk_count || (va & 15u)) return NULL;
    return thunk_names[(va - GUEST_THUNK_BASE) / 16u];
}

/* x86 recomp_lookup*: the host code ported from Windows asks by kind. */
recomp_func_t recomp_lookup(uint32_t va)
{
    return in_image(va) ? (recomp_func_t)void_dispatch_find(va) : NULL;
}

recomp_func_t recomp_lookup_import(uint32_t va)
{
    return void_thunk_name(va) ? (recomp_func_t)void_dispatch_find(va) : NULL;
}

recomp_func_t recomp_lookup_manual(uint32_t va)
{
    (void)va;
    return NULL;
}

/* VOID_COUNT_THUNKS=1: count guest calls into each host thunk (Win32 and COM
 * methods all go through void_resolve) and log the busiest per frame. */
static int count_thunks = -1;
static uint32_t *thunk_calls;
static struct {
    uint32_t va;
    const char *name, *route;
    uint64_t calls;
} d3dx_census[32];
static unsigned d3dx_census_count;

void void_d3dx_census_track(uint32_t va, const char *name, const char *route)
{
    if (!va) return;
    for (unsigned i = 0; i < d3dx_census_count; ++i) if (d3dx_census[i].va == va) return;
    if (d3dx_census_count == sizeof d3dx_census / sizeof d3dx_census[0])
        void_fatal("D3DX census table full");
    d3dx_census[d3dx_census_count].va = va;
    d3dx_census[d3dx_census_count].name = name;
    d3dx_census[d3dx_census_count++].route = route;
}

void void_thunk_stats(uint32_t frames)
{
    if (count_thunks <= 0 || !thunk_calls || !frames) return;
    for (unsigned i = 0; i < d3dx_census_count; ++i)
        void_log("[d3dx-census] %s %s calls=%llu", d3dx_census[i].name, d3dx_census[i].route,
                 (unsigned long long)d3dx_census[i].calls);
    for (int rank = 0; rank < 12; ++rank) {
        uint32_t best = 0, best_i = 0;
        for (uint32_t i = 0; i < thunk_count; ++i) if (thunk_calls[i] > best) { best = thunk_calls[i]; best_i = i; }
        if (!best) break;
        void_log("[thunks] %8.1f/frame %s", (double)best / frames, thunk_names[best_i]);
        thunk_calls[best_i] = 0;
    }
    memset(thunk_calls, 0, thunk_count * sizeof *thunk_calls);
}

/* VOID_TRACE_CALLS=va[,va...] (hex, up to 8): indirect calls to these guest
 * functions log the object (ECX), the calling function and the EAX returned,
 * whenever the result for that object changes. Only the machine holder runs
 * guest code, so the bookkeeping needs no lock. */
#define TRACE_MAX 8
#define TRACE_OBJECTS 32
static int trace_n = -1;
static uint32_t trace_va[TRACE_MAX];
static void_fn trace_real[TRACE_MAX];
static struct { uint32_t ecx, eax, calls; } trace_obj[TRACE_MAX][TRACE_OBJECTS];

static void trace_call(int k)
{
    uint32_t ecx = g_ecx, caller = g_cur_func;
    if (void_verbose) void_log("[trace] enter %08X(ecx=%08X) from %08X", trace_va[k], ecx, caller);
    trace_real[k]();
    uint32_t eax = g_eax;
    int i = 0;
    while (i < TRACE_OBJECTS - 1 && trace_obj[k][i].ecx && trace_obj[k][i].ecx != ecx) ++i;
    if (trace_obj[k][i].ecx != ecx || trace_obj[k][i].eax != eax || !trace_obj[k][i].calls) {
        char peek[80] = "";
        if (eax >= 0x10000u && void_vm_readable(eax, 32)) {
            /* What the result points at: printable bytes, '.' for the rest (UTF-16 shows as "n.a.m.e."). */
            size_t n = (size_t)snprintf(peek, sizeof peek, " [");
            for (uint32_t b = 0; b < 32 && n < sizeof peek - 2; ++b) {
                uint8_t c = MEM8(eax + b);
                peek[n++] = (char)(c >= 32 && c < 127 ? c : '.');
            }
            peek[n++] = ']';
            peek[n] = 0;
        }
        void_log("[trace] %08X(ecx=%08X) from %08X -> %08X after %u calls%s", trace_va[k], ecx, caller, eax,
            trace_obj[k][i].calls, peek);
        trace_obj[k][i].ecx = ecx;
        trace_obj[k][i].eax = eax;
        trace_obj[k][i].calls = 0;
    }
    ++trace_obj[k][i].calls;
}

#define TRACE_TRAMPOLINE(k) static void trace_trampoline##k(void) { trace_call(k); }
TRACE_TRAMPOLINE(0) TRACE_TRAMPOLINE(1) TRACE_TRAMPOLINE(2) TRACE_TRAMPOLINE(3)
TRACE_TRAMPOLINE(4) TRACE_TRAMPOLINE(5) TRACE_TRAMPOLINE(6) TRACE_TRAMPOLINE(7)
static const void_fn trace_trampolines[TRACE_MAX] = {
    trace_trampoline0, trace_trampoline1, trace_trampoline2, trace_trampoline3,
    trace_trampoline4, trace_trampoline5, trace_trampoline6, trace_trampoline7,
};

static void_fn trace_wrap(uint32_t va, void_fn fn)
{
    if (trace_n < 0) {
        trace_n = 0;
        const char *env = getenv("VOID_TRACE_CALLS");
        for (char *end; env && *env && trace_n < TRACE_MAX; env = *end ? end + 1 : end) {
            uint32_t v = (uint32_t)strtoul(env, &end, 16);
            if (end == env) break;
            trace_va[trace_n++] = v;
        }
        void_log("[trace] configured %d targets", trace_n);
    }
    for (int k = 0; k < trace_n; ++k) {
        if (trace_va[k] != va) continue;
        trace_real[k] = fn;
        return trace_trampolines[k];
    }
    return fn;
}

static recomp_func_t resolve_slow_body(uint32_t va);
/* parallel-guest: module attach (void_module_prepare_call) and the dispatch lookup/trace wrappers are host
 * state; take the recursive host lock on the miss path. Cache hits in void_resolve stay lock-free. */
static __attribute__((noinline)) recomp_func_t resolve_slow(uint32_t va)
{
    if (__atomic_load_n(&parallel_guest, __ATOMIC_ACQUIRE) > 0) {
        void_host_lock();
        recomp_func_t fn = resolve_slow_body(va);
        void_host_unlock();
        return fn;
    }
    return resolve_slow_body(va);
}

static recomp_func_t resolve_slow_body(uint32_t va)
{
    void_module_prepare_call(va);
    if (__builtin_expect(count_thunks != 0, 0)) {
        if (count_thunks < 0) {
            const char *env = getenv("VOID_COUNT_THUNKS");
            count_thunks = env && *env == '1';
            if (count_thunks) thunk_calls = (uint32_t *)calloc(MAX_THUNKS, sizeof *thunk_calls);
        }
        if (count_thunks && va >= GUEST_THUNK_BASE && va < GUEST_THUNK_BASE + 16u * thunk_count)
            ++thunk_calls[(va - GUEST_THUNK_BASE) >> 4];
        for (unsigned i = 0; i < d3dx_census_count; ++i)
            if (d3dx_census[i].va == va) { ++d3dx_census[i].calls; break; }
    }
    uint32_t slot = resolve_slot(va);
    if (__builtin_expect(va != 0, 1)) {
        void_fn hit = resolve_cache_get(slot, va);
        if (__builtin_expect(hit != NULL, 1)) return (recomp_func_t)hit;
    }
    void_fn fn = void_dispatch_find(va);
    if (__builtin_expect(fn != NULL, 1)) {
        if (__builtin_expect(trace_n != 0, 0)) fn = trace_wrap(va, fn);
        if (__builtin_expect(count_thunks == 0, 1)) resolve_cache_put(slot, va, fn);   /* counting needs every call here */
        return (recomp_func_t)fn;
    }
    if (va == RECOMP_RETADDR) void_lift_trap(va, "return-address marker used as a call target");
    if (va < 0x10000u) void_lift_trap(va, "null or low guest control-flow target");
    if (in_image(va)) void_lift_trap(va, "unresolved guest control-flow target (not lifted)");
    void_lift_trap(va, "control-flow target outside every lifted image and thunk");
    return NULL;
}

/* Keep the common cache hit free of the diagnostic/miss path's saved registers. */
recomp_func_t void_resolve(uint32_t va)
{
#if SS_PARALLEL_GUEST_BUILD
    uint64_t e = atomic_load_explicit(&resolve_cache[resolve_slot(va)], memory_order_relaxed);
    if (__builtin_expect((uint32_t)(e >> 32) == va, 1))
        return (recomp_func_t)((uintptr_t)resolve_cache + (intptr_t)(int32_t)(uint32_t)e);
    return resolve_slow(va);
#endif
    if (__builtin_expect(count_thunks == 0, 1)) {
        uint32_t slot = resolve_slot(va);
        void_fn hit = resolve_cache_get(slot, va);
        if (__builtin_expect(va && hit, 1)) return (recomp_func_t)hit;
    }
    return resolve_slow(va);
}

/* ---------------------------------------------------------------- traps */
static atomic_int dumping;

void void_dump_state(const char *why)
{
    void_log("[void] ===== state dump: %s =====", why ? why : "");
#if defined(VOID_CPU_TLS)
    if (!void_cpu()) { void_log("[void] no guest CPU bound to this thread"); return; }
#endif
    void_log("[void] cur=%08X EAX=%08X ECX=%08X EDX=%08X EBX=%08X ESP=%08X EBP=%08X ESI=%08X EDI=%08X FS=%08X",
        g_cur_func, g_eax, g_ecx, g_edx, g_ebx, g_esp, g_ebp, g_esi, g_edi, g_fs_base);
    void_log("[void] x87 top=%d cw=%04X st0=%g st1=%g flags k=%u a=%08X b=%08X cf=%u",
        g_fp_top, g_fpu_cw, g_st[0], g_st[1], g_flag_k, g_flag_a, g_flag_b, g_flag_cf);
    if (void_vm_readable(g_esp, 64)) {
        void_log("[void] stack %08X: %08X %08X %08X %08X %08X %08X %08X %08X", g_esp,
            MEM32(g_esp), MEM32(g_esp + 4), MEM32(g_esp + 8), MEM32(g_esp + 12),
            MEM32(g_esp + 16), MEM32(g_esp + 20), MEM32(g_esp + 24), MEM32(g_esp + 28));
    }
    char line[1024];
    size_t used = 0;
    uint32_t end = g_enter_idx, count = end < 48 ? end : 48;
    used += (size_t)snprintf(line + used, sizeof line - used, "[void] last entries:");
    for (uint32_t i = end - count; i != end; ++i) {
        used += (size_t)snprintf(line + used, sizeof line - used, " %08X", g_enter_trace[i & (VOID_ENTER_RING - 1)]);
        if (used > sizeof line - 16) { void_log("%s", line); used = 0; line[0] = 0; }
    }
    if (used) void_log("%s", line);
    end = g_icall_trace_idx; count = end < 24 ? end : 24;
    used = 0;
    used += (size_t)snprintf(line + used, sizeof line - used, "[void] last icalls (from->to):");
    for (uint32_t i = end - count; i != end; ++i) {
        uint32_t k = i & (ICALL_TRACE_SIZE - 1);
        const char *name = void_thunk_name(g_icall_trace[k]);
        used += (size_t)snprintf(line + used, sizeof line - used, " %08X->%08X%s%s",
            g_icall_from[k], g_icall_trace[k], name ? ":" : "", name ? name : "");
        if (used > sizeof line - 80) { void_log("%s", line); used = 0; line[0] = 0; }
    }
    if (used) void_log("%s", line);
    void_log_flush();
}

static void log_code_address(const char *what, uintptr_t pc);

/* The lifted callers of a host trap: generated functions keep frame records. */
static void log_caller_backtrace(void)
{
#if defined(__aarch64__)
    uintptr_t fp = (uintptr_t)__builtin_frame_address(0), low = fp;
    for (int depth = 0; depth < 48 && fp >= low && fp - low < (96u << 20) && !(fp & 15); ++depth) {
        const uintptr_t *record = (const uintptr_t *)fp;
        uintptr_t next = record[0], ret = record[1];
        log_code_address("caller", ret);
        if (next <= fp) break;
        fp = next;
    }
#endif
}

_Noreturn void void_fatal(const char *fmt, ...)
{
    va_list ap;
    char message[1024];
    va_start(ap, fmt);
    vsnprintf(message, sizeof message, fmt, ap);
    va_end(ap);
    void_log("[void] FATAL: %s", message);
    if (!atomic_exchange(&dumping, 1)) {
        log_caller_backtrace();
        void_dump_state(message);
    }
    void_log_flush();
    _exit(70);
}

_Noreturn void x87_locals_fail(uint32_t address)
{
    static atomic_flag reported = ATOMIC_FLAG_INIT;
    if (!atomic_flag_test_and_set_explicit(&reported, memory_order_relaxed)) {
        void_log("[x87-locals] summary mismatch at %08X", address);
        void_log_flush();
    }
    abort();
}

void void_lift_trap(uint32_t address, const char *instruction)
{
    extern void void_process_exit(uint32_t, int);
    if (address == 0x00668683u) void_process_exit(65, 0);
    const char *name = void_thunk_name(address);
    void_fatal("guest trap at %08X%s%s: %s (caller %08X)", address, name ? " " : "", name ? name : "",
        instruction, g_cur_func);
}

/* Validation builds (build_android.py --protocol-check) report each call site
 * whose callee changed a register its summary keeps, and each x87-rewritten
 * body that left the global stack window at the wrong depth; once each. */
static int seen_once(uint32_t key)
{
    static uint32_t seen[4096];
    static unsigned count;
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    int fresh = 1;
    pthread_mutex_lock(&lock);
    for (unsigned i = 0; i < count; ++i)
        if (seen[i] == key) { fresh = 0; break; }
    if (fresh && count < sizeof seen / sizeof seen[0]) seen[count++] = key;
    pthread_mutex_unlock(&lock);
    return fresh;
}

void recomp_protocol_violation(uint32_t site, uint32_t target, uint32_t regs)
{
    if (seen_once(site ^ (regs << 24)))
        void_log("[protocol] site %08X target %08X regs %02X", site, target, regs);
}

void recomp_x87_violation(uint32_t va, int found, int expected)
{
    if (seen_once(va ^ 0x80000000u))
        void_log("[x87] %08X net %d expected %d", va, found, expected);
}

/* A host code address as module+offset (llvm-symbolizer resolves it against
 * the unstripped libut3.so); production builds keep no guest call trace. */
static void log_code_address(const char *what, uintptr_t pc)
{
    Dl_info info;
    if (pc && dladdr((void *)pc, &info) && info.dli_fbase) {
        const char *slash = info.dli_fname ? strrchr(info.dli_fname, '/') : NULL;
        const char *module = slash ? slash + 1 : info.dli_fname ? info.dli_fname : "?";
        void_log("[void] %s %p = %s+0x%lx%s%s", what, (void *)pc, module,
                 (unsigned long)(pc - (uintptr_t)info.dli_fbase), info.dli_sname ? " " : "",
                 info.dli_sname ? info.dli_sname : "");
    } else {
        void_log("[void] %s %p", what, (void *)pc);
    }
}

static void log_host_backtrace(const void *context)
{
#if defined(__aarch64__)
    const ucontext_t *uc = (const ucontext_t *)context;
    if (!uc) return;
    uintptr_t sp = (uintptr_t)uc->uc_mcontext.sp, fp = (uintptr_t)uc->uc_mcontext.regs[29];
    log_code_address("pc", (uintptr_t)uc->uc_mcontext.pc);
    log_code_address("lr", (uintptr_t)uc->uc_mcontext.regs[30]);
    /* Frame records live on the faulting thread's stack, above its SP. */
    for (int depth = 0; depth < 48 && fp >= sp && fp - sp < (96u << 20) && !(fp & 15); ++depth) {
        const uintptr_t *record = (const uintptr_t *)fp;
        uintptr_t next = record[0], ret = record[1];
        log_code_address("frame", ret);
        if (next <= fp) break;
        fp = next;
    }
#else
    (void)context;
#endif
}

static struct sigaction previous_actions[NSIG];
static volatile sig_atomic_t crash_marker = -1;

void void_note_first_present(void) { port_crash_marker_present(crash_marker); }
void void_note_clean_exit(void) { port_crash_marker_clean(crash_marker); }

static void on_signal(int signo, siginfo_t *info, void *context)
{
#ifdef SS_IMAGE_AUDIT
    extern int void_image_audit_fault(uintptr_t fault, void *context);
    if (signo == SIGSEGV && void_image_audit_fault((uintptr_t)info->si_addr, context)) return;
#endif
    int saved_errno = errno;
    sig_atomic_t previous_log_signal = log_signal_enter();
    port_crash_marker_signal(crash_marker, signo);
    /* One snapshot of lines already queued, before the diagnostic text. */
    void_log_flush();
    uintptr_t fault = (uintptr_t)info->si_addr;
    char where[96] = "";
    if (fault >= VOID_GUEST_BASE && fault < VOID_GUEST_BASE + VOID_GUEST_SPAN)
        snprintf(where, sizeof where, " (guest VA %08X)", (uint32_t)(fault - VOID_GUEST_BASE));
    void_log("[void] host signal %d code %d at %p%s", signo, info->si_code, info->si_addr, where);
    if (!atomic_exchange(&dumping, 1)) {
        log_host_backtrace(context);
        void_dump_state("host signal");
    }
    void_log_flush();
    sigaction(signo, &previous_actions[signo], NULL);
    if (info->si_code <= 0 || signo == SIGABRT) raise(signo);
    log_signal_leave(previous_log_signal);
    errno = saved_errno;
}

void void_install_fault_handlers(void)
{
    crash_marker = port_crash_marker_open();
    static char alt[256 * 1024];
    stack_t ss = { .ss_sp = alt, .ss_size = sizeof alt, .ss_flags = 0 };
    sigaltstack(&ss, NULL);
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = on_signal;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&sa.sa_mask);
    int signals[] = { SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGABRT };
    for (size_t i = 0; i < sizeof signals / sizeof signals[0]; ++i)
        sigaction(signals[i], &sa, &previous_actions[signals[i]]);
}

/* ---------------------------------------------------------------- CPUID */
/* Captured on the Windows PC the x86 build was validated on (Ryzen 7 5700X),
 * so the guest picks the same MMX/SSE/SSE2 library paths it ran there. */
static const uint32_t cpuid_table[][5] = {
    {0x00000000u, 0x00000010u, 0x68747541u, 0x444D4163u, 0x69746E65u},
    {0x00000001u, 0x00A20F12u, 0x08100800u, 0x7EF8320Bu, 0x178BFBFFu},
    {0x00000007u, 0x00000000u, 0x219C97A9u, 0x0040068Cu, 0x00000010u},
    {0x80000000u, 0x80000023u, 0x68747541u, 0x444D4163u, 0x69746E65u},
    {0x80000001u, 0x00A20F12u, 0x20000000u, 0x75C237FFu, 0x2FC3FBFFu},
    {0x80000002u, 0x20444D41u, 0x657A7952u, 0x2037206Eu, 0x30303735u},
    {0x80000003u, 0x2D382058u, 0x65726F43u, 0x6F725020u, 0x73736563u},
    {0x80000004u, 0x2020726Fu, 0x20202020u, 0x20202020u, 0x00202020u},
    {0x80000005u, 0xFF40FF40u, 0xFF40FF40u, 0x20080140u, 0x20080140u},
    {0x80000006u, 0x48002200u, 0x68004200u, 0x02006140u, 0x01009140u},
};

extern uint32_t void_guest_cpu_count(void);
extern uint32_t void_guest_cpu_id(void);
void void_cpuid(uint32_t leaf, uint32_t subleaf)
{
    (void)subleaf;
    if (leaf == 0x80000008u) {
        uint32_t count = void_guest_cpu_count();
        g_eax = 0x00002020u; /* Virtual 32-bit physical/linear address widths. */
        g_ebx = g_edx = 0;
        /* Legacy UE3 reads the entire ECX + 1 as its core count. A zero
         * APIC-width field also selects Valve's exact NC + 1 fallback. */
        g_ecx = count - 1;
        return;
    }
    for (size_t i = 0; i < sizeof cpuid_table / sizeof cpuid_table[0]; ++i) {
        if (cpuid_table[i][0] == leaf) {
            g_eax = cpuid_table[i][1]; g_ebx = cpuid_table[i][2];
            g_ecx = cpuid_table[i][3]; g_edx = cpuid_table[i][4];
            if (leaf == 1) {
                uint32_t count = void_guest_cpu_count();
                g_ebx = (g_ebx & 0x0000FFFFu) | (count << 16) | (void_guest_cpu_id() << 24);
                if (count == 1) g_edx &= ~(1u << 28);
            }
            return;
        }
    }
    g_eax = g_ebx = g_ecx = g_edx = 0;
}

uint64_t void_cmpxchg8b(uint32_t address, uint64_t expected, uint64_t replacement, uint32_t instruction)
{
    /* The caller owns the FIFO machine lock: no other guest load/store can run
     * during this instruction. Byte accesses also support unaligned and split
     * cache-line/page operands without ARM64's unaligned atomic fault. */
    if (!void_vm_readable(address, 8) || !void_vm_writable(address, 8))
        void_lift_trap(instruction, "CMPXCHG8B requires a readable/writable 8-byte operand");
    atomic_thread_fence(memory_order_seq_cst);
    volatile uint8_t *bytes = (volatile uint8_t *)GPTR(address);
    uint64_t old = 0;
    for (unsigned i = 0; i < 8; ++i) old |= (uint64_t)bytes[i] << (8 * i);
    uint64_t value = old == expected ? replacement : old;
    /* x86 performs a write cycle on failure too; validate all bytes before any write. */
    for (unsigned i = 0; i < 8; ++i) bytes[i] = (uint8_t)(value >> (8 * i));
    atomic_thread_fence(memory_order_seq_cst);
    return old;
}

void void_fpu_clear_exceptions(uint32_t address)
{
    /* FNCLEX clears IE..ES/SF and B; the existing condition/TOP encoding survives. */
    g_fpu_sw &= (uint16_t)~0x80FFu;
    if (void_fpu_cmp >= 0x10000 && void_fpu_cmp <= 0x1FFFF)
        void_fpu_cmp &= ~0x80FF;
    else if (void_fpu_cmp < -1 || void_fpu_cmp > 2)
        void_lift_trap(address, "invalid x87 status encoding at FNCLEX");
    /* shortcut: arithmetic does not accumulate x87 sticky exceptions; extend producers and FNSTSW before claiming full exception status. */
}

/* ----------------------------------------------------------- FPREM/FPREM1 */
/* The x86 host executed the real instruction on the two doubles; here the
 * same double-model operation is computed exactly: the IEEE remainder of two
 * doubles is exact, and so is the partial-remainder step for exponent gaps
 * below 64, which is every case the Windows host accepted. */
void void_fpu_remainder(uint32_t address, int nearest)
{
    /* g_fp_top is an unbounded balance counter, not architectural x87 tags. */
    if (nearest != 0 && nearest != 1)
        void_lift_trap(address, "unsupported FPREM mode");
    double x = g_st[0], y = g_st[1];
    uint16_t status = 0;
    if (isnan(y) || isnan(x)) {
        /* Quiet an SNaN, then keep the larger fraction. Equal fractions keep
         * the positive NaN. A single NaN operand is that value, quieted. */
        uint64_t xb, yb;
        memcpy(&xb, &x, sizeof xb);
        memcpy(&yb, &y, sizeof yb);
        int xn = (xb & 0x7ff0000000000000ull) == 0x7ff0000000000000ull && (xb & 0x000fffffffffffffull);
        int yn = (yb & 0x7ff0000000000000ull) == 0x7ff0000000000000ull && (yb & 0x000fffffffffffffull);
        uint64_t bits;
        if (xn && yn) {
            xb |= 0x0008000000000000ull;
            yb |= 0x0008000000000000ull;
            uint64_t fx = xb & 0x000fffffffffffffull, fy = yb & 0x000fffffffffffffull;
            if (fx != fy) bits = fx > fy ? xb : yb;
            else if ((xb ^ yb) & 0x8000000000000000ull) bits = (xb & 0x8000000000000000ull) ? yb : xb;
            else bits = xb;
        } else {
            bits = (xn ? xb : yb) | 0x0008000000000000ull;
        }
        memcpy(&g_st[0], &bits, sizeof bits);
        g_st_i64[0] = 0;
        void_fpu_cmp = (int)0x10000u;
        return;
    }
    if (isinf(x) || y == 0.0) {
        /* Masked invalid operation: the x87 "real indefinite" QNaN. */
        uint64_t indefinite = 0xFFF8000000000000ull;
        memcpy(&g_st[0], &indefinite, sizeof indefinite);
        g_st_i64[0] = 0;
        void_fpu_cmp = (int)0x10000u;
        return;
    }
    if (isinf(y) || x == 0.0) {
        g_st_i64[0] = 0;          /* x unchanged, quotient 0 */
        void_fpu_cmp = (int)0x10000u;
        return;
    }
    int ex, ey;
    frexp(x, &ex); frexp(y, &ey);
    if (ex - ey < 64) {
        /* fmod and remainder are exact in IEEE arithmetic. The quotient's
         * low three bits (C0 C3 C1 = Q2 Q1 Q0) come from the exact truncated
         * remainder modulo 8|y|: r8 - rt = q8 * y with q8 in 0..7, so the
         * rounded division is within an ulp of a small integer. */
        double rt = fmod(x, y);
        double r8 = fmod(x, 8.0 * y);
        if (isinf(8.0 * y)) r8 = x;   /* |y| near DBL_MAX: |q| < 8 already */
        uint32_t q = (uint32_t)nearbyint(fabs((r8 - rt) / y)) & 7u;
        double r = rt;
        if (nearest) {
            double rn = remainder(x, y);
            if (rn != rt) q = (q + 1u) & 7u;  /* quotient rounded away from zero */
            r = rn;
        }
        if (q & 1u) status |= 0x0200u;   /* C1 = Q0 */
        if (q & 2u) status |= 0x4000u;   /* C3 = Q1 */
        if (q & 4u) status |= 0x0100u;   /* C0 = Q2 */
        g_st[0] = r;
    } else {
        /* Partial reduction (C2 = 1): reduce by y * 2^(D - N), N in 32..63,
         * exactly; callers loop until C2 clears, and the remainder they reach
         * is the same exact fmod/remainder whichever N the hardware used. */
        int n = 32 + ((ex - ey) & 31);
        g_st[0] = fmod(x, ldexp(y, ex - ey - n));
        status |= 0x0400u;
    }
    g_st_i64[0] = 0;
    void_fpu_cmp = (int)(0x10000u | status);
}
