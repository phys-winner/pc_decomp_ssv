/* One native AAudio sink for FMOD and Bink. BioShock's FIFO producer/callback
 * separation adapted to two sources; no Win32 audio renderer participates. */
#define _GNU_SOURCE
#include "host.h"
#include "ss_audio.h"
#include "audio_compat.h"
#include <stdatomic.h>
#include <string.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>
#include <sys/syscall.h>

pthread_mutex_t ss_audio_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_once_t once = PTHREAD_ONCE_INIT;
static _Atomic int failed;
static AAudioStream *stream;
static _Atomic uint64_t callbacks;
static _Atomic uint64_t pcm_samples, pcm_nonzero;
static _Atomic uint64_t callback_lock_misses, callback_silent;
static int sink_profile, pcm_profile;
static uint32_t output_channels = 2;
static _Atomic uint64_t clipped_samples;
int ss_audio_output_mode(void)
{
    const char *s = getenv("SS_AUDIO_OUTPUT");
    return s && !strcmp(s, "surround") ? 1 : s && !strcmp(s, "legacy") ? 2 : 0;
}

static void mix(int16_t *out, uint32_t frames)
{
    memset(out, 0, (size_t)frames * output_channels * sizeof(*out));
    if (void_audio_pause_state() & 1) return;
    if (pthread_mutex_trylock(&ss_audio_mutex)) { atomic_fetch_add(&callback_lock_misses, 1); return; }
    for (uint32_t at = 0; at < frames;) {
        int32_t sum[SS_AUDIO_BLOCK * 6] = {0}, bink[SS_AUDIO_BLOCK * 2] = {0};
        uint32_t n = frames-at < SS_AUDIO_BLOCK ? frames-at : SS_AUDIO_BLOCK;
        ss_fmod_mix(sum, n, output_channels); ss_bink_mix(bink, n);
        for (uint32_t i = 0; i < n; ++i) {
            sum[i*output_channels] += bink[2*i];
            sum[i*output_channels+1] += bink[2*i+1];
        }
        uint64_t clipped = 0;
        for (uint32_t i = 0; i < n*output_channels; ++i) {
            clipped += sum[i] > 32767 || sum[i] < -32768;
            out[at*output_channels+i] = sum[i] > 32767 ? 32767 : sum[i] < -32768 ? -32768 : sum[i];
        }
        atomic_fetch_add_explicit(&clipped_samples, clipped, memory_order_relaxed);
        at += n;
    }
    pthread_mutex_unlock(&ss_audio_mutex);
}
static aaudio_data_callback_result_t render(AAudioStream *s, void *u, void *out, int32_t n)
{
    (void)s; (void)u;
    if (n > 0) mix(out, (uint32_t)n);
    if (pcm_profile && n > 0) {
        const int16_t *pcm = out;
        uint64_t nonzero = 0;
        for (int32_t i = 0; i < n * output_channels; ++i) nonzero += pcm[i] != 0;
        if (!nonzero) atomic_fetch_add(&callback_silent, 1);
        atomic_fetch_add(&pcm_samples, (uint64_t)n * output_channels);
        atomic_fetch_add(&pcm_nonzero, nonzero);
    }
    atomic_fetch_add(&callbacks, 1);
    return AAUDIO_CALLBACK_RESULT_CONTINUE;
}
static void error(AAudioStream *s, void *u, aaudio_result_t e)
{ (void)s; (void)u; (void)e; atomic_store(&failed, 1); }
static int open_stream(aaudio_performance_mode_t mode, uint32_t count)
{
    AAudioStreamBuilder *b = NULL;
    if (AAudio_createStreamBuilder(&b) != AAUDIO_OK) return 0;
    AAudioStreamBuilder_setDirection(b, AAUDIO_DIRECTION_OUTPUT);
    AAudioStreamBuilder_setFormat(b, AAUDIO_FORMAT_PCM_I16);
    AAudioStreamBuilder_setSampleRate(b, SS_AUDIO_RATE);
    aaudio_game_channels(b, (int)count);
    AAudioStreamBuilder_setSharingMode(b, AAUDIO_SHARING_MODE_SHARED);
    AAudioStreamBuilder_setPerformanceMode(b, mode);
    aaudio_game_attributes(b, AAUDIO_CONTENT_TYPE_MUSIC);
    AAudioStreamBuilder_setDataCallback(b, render, NULL);
    AAudioStreamBuilder_setErrorCallback(b, error, NULL);
    aaudio_result_t r = AAudioStreamBuilder_openStream(b, &stream);
    AAudioStreamBuilder_delete(b);
    if (r != AAUDIO_OK) { stream = NULL; return 0; }
    if (AAudioStream_getSampleRate(stream) != SS_AUDIO_RATE ||
        AAudioStream_getChannelCount(stream) != (int32_t)count || AAudioStream_getFormat(stream) != AAUDIO_FORMAT_PCM_I16) {
        AAudioStream_close(stream); stream = NULL; return 0;
    }
    output_channels = count;
    int burst = AAudioStream_getFramesPerBurst(stream);
    AAudioStream_setBufferSizeInFrames(stream, burst * 2);
    if (AAudioStream_requestStart(stream) != AAUDIO_OK) {
        AAudioStream_close(stream); stream = NULL; return 0;
    }
    void_log("[ss-audio] AAudio 48000 PCM16 channels=%u: burst %d buffer %d performance %d",
        count, burst, AAudioStream_getBufferSizeInFrames(stream), AAudioStream_getPerformanceMode(stream));
    return 1;
}
static pthread_mutex_t rest_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t rest_over;
static pthread_once_t rest_once = PTHREAD_ONCE_INIT;
static void rest_init(void)
{
    pthread_condattr_t attr;
    pthread_condattr_init(&attr);
    pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
    pthread_cond_init(&rest_over, &attr);
    pthread_condattr_destroy(&attr);
}

void ss_audio_wake(void)
{
    pthread_once(&rest_once, rest_init);
    pthread_mutex_lock(&rest_lock);
    pthread_cond_signal(&rest_over);
    pthread_mutex_unlock(&rest_lock);
}

/* Only sleep through the surplus above the unchanged lead, in output frames.
 * Keep the 2 ms retry for an empty queue, null clock or inconsistent snapshot.
 * Lifecycle changes interrupt either wait, including a fast pause/resume. */
static void rest(uint64_t pause, uint32_t ahead)
{
    pthread_once(&rest_once, rest_init);
    pthread_mutex_lock(&rest_lock);
    if (void_audio_pause_state() == pause) {
        if (pause & 1) {
            pthread_cond_wait(&rest_over, &rest_lock);
        } else {
            struct timespec until;
            clock_gettime(CLOCK_MONOTONIC, &until);
            long ns = stream ? (long)((uint64_t)ahead * 1000000000 / SS_AUDIO_RATE) : 0;
            until.tv_nsec += ns < 2000000 ? 2000000 : ns > 20000000 ? 20000000 : ns;
            if (until.tv_nsec >= 1000000000) { until.tv_nsec -= 1000000000; ++until.tv_sec; }
            pthread_cond_timedwait(&rest_over, &rest_lock, &until);
        }
    }
    pthread_mutex_unlock(&rest_lock);
}


/* One line per 10 s, and only when a fault was counted (or with the frame log): the log of a player who reports a crackle
 * has to show where it comes from. */
static void report_faults(uint64_t now, int xruns_now)
{
    static uint64_t at, misses_seen, clipped_seen;
    static int xruns_seen, running;   /* the first line counts the silence before the first block and the first load */
    static struct ss_fmod_faults seen;
    if (!at) at = now;
    if (now - at < 10000000000ull) return;
    struct ss_fmod_faults f;
    ss_fmod_faults(&f);
    uint64_t misses = atomic_load(&callback_lock_misses), clipped = atomic_load(&clipped_samples);
    int xruns = xruns_now >= xruns_seen ? xruns_now - xruns_seen : xruns_now;   /* a new stream counts from 0 */
    if (f.blocks != seen.blocks && (sink_profile || xruns || misses != misses_seen || clipped != clipped_seen ||
        f.short_frames != seen.short_frames || f.engine_starved != seen.engine_starved || f.boundary_attacks != seen.boundary_attacks))
        void_log("[ss-audio] %s%.0f s: blocks=%llu short_frames=%llu in %llu callbacks, xruns=%d lock_misses=%llu clipped=%llu "
                 "engine starved %llu of %llu mixes, limited=%llu attacks=%llu, engine waits=%llu gave up=%llu", running ? "" : "(start) ", (now - at) / 1e9,
            (unsigned long long)(f.blocks - seen.blocks), (unsigned long long)(f.short_frames - seen.short_frames),
            (unsigned long long)(f.short_callbacks - seen.short_callbacks), xruns, (unsigned long long)(misses - misses_seen),
            (unsigned long long)(clipped - clipped_seen), (unsigned long long)(f.engine_starved - seen.engine_starved),
            (unsigned long long)(f.engine_mixes - seen.engine_mixes), (unsigned long long)(f.limited - seen.limited),
            (unsigned long long)(f.boundary_attacks - seen.boundary_attacks), (unsigned long long)(f.engine_waits - seen.engine_waits),
            (unsigned long long)(f.engine_gave_up - seen.engine_gave_up));
    if (f.blocks) running = 1;
    at = now; seen = f; misses_seen = misses; clipped_seen = clipped; xruns_seen = xruns_now;
}

static int reopen_stream(void)
{
    if (ss_audio_output_mode() == 1) {
        if (open_stream(AAUDIO_PERFORMANCE_MODE_LOW_LATENCY, 6) || open_stream(AAUDIO_PERFORMANCE_MODE_NONE, 6)) return 1;
        void_log("[ss-audio] 5.1 unavailable: using stereo fold-down; retry 5.1 on next reopen");
    }
    return open_stream(AAUDIO_PERFORMANCE_MODE_LOW_LATENCY, 2) || open_stream(AAUDIO_PERFORMANCE_MODE_NONE, 2);
}
static void *worker(void *unused)
{
    ss_thread_start("ss-fmod-native", ss_affinity_enabled() == 5 ? 3 : 0);
    (void)unused;
    pthread_setname_np(pthread_self(), "ss-fmod-native");
    void_machine_audio_priority();
    {
        extern void crashday_adpf_note_tid(int32_t);
        crashday_adpf_note_tid((int32_t)syscall(SYS_gettid));
    }
    uint64_t epoch = UINT64_MAX, retry_at = 0, delay = 20000000, last_callback = 0, last_count = 0;
    uint64_t null_at = void_monotonic_ns(), sink_report_at = 0;
    uint64_t lock_wait_ns=0, mix_ns=0, attempts=0, blocks=0, last_block_at=0, mix_started=0;
    for (;;) {
        uint64_t now = void_monotonic_ns(), pause = void_audio_pause_state();
        uint64_t count = atomic_load(&callbacks);
        if (count != last_count) { last_count = count; last_callback = now; }
        if (stream && now - last_callback > 1000000000ull) atomic_store(&failed, 1);
        if (stream && (pause != epoch || atomic_exchange(&failed, 0))) {
            AAudioStream_requestStop(stream); AAudioStream_close(stream); stream = NULL;
            retry_at = now + delay;
        }
        epoch = pause;
        if (stream) report_faults(now, AAudioStream_getXRunCount(stream));
        if (sink_profile && stream && now - sink_report_at >= 5000000000ull) {
            sink_report_at = now;
            void_log("[ss-audio] sink callbacks=%llu xruns=%d pcm_profile=%d samples=%llu nonzero=%llu lock_misses=%llu silent_callbacks=%llu lock_wait_ms=%.2f mix_ms=%.2f attempts=%llu blocks=%llu clipped_samples=%llu",
                (unsigned long long)count, AAudioStream_getXRunCount(stream), pcm_profile,
                (unsigned long long)atomic_load(&pcm_samples),
                (unsigned long long)atomic_load(&pcm_nonzero),
                (unsigned long long)atomic_load(&callback_lock_misses),
                (unsigned long long)atomic_load(&callback_silent),
                lock_wait_ns/1e6, mix_ns/1e6, (unsigned long long)attempts, (unsigned long long)blocks,
                (unsigned long long)atomic_load(&clipped_samples));
            lock_wait_ns=mix_ns=attempts=blocks=0;
        }
        int produced = 0;
        uint32_t ahead = 0;
        if (!(pause & 1)) {
            if (!stream && now >= retry_at) {
                atomic_store(&failed, 0);
                if (reopen_stream()) {
                    delay = 20000000; last_callback = now;
                } else {
                    retry_at = now + delay;
                    if (delay < 2000000000ull) delay *= 2;
                    if (delay > 2000000000ull) delay = 2000000000ull;
                }
            }
            /* Guest producer holds the machine, but never the callback mutex
             * while calling the lifted DSP graph. Stop/close serialize here. */
            if (ss_fmod_needs_produce(&ahead)) {
                uint64_t wait_at = sink_profile ? void_monotonic_ns() : 0;
                void_machine_enter();
                uint64_t mix_at = sink_profile ? void_monotonic_ns() : 0;
                uint64_t inner_wait_at = sink_profile ? void_lock_wait_ns() : 0;
                struct timespec cpu_begin = {0}, cpu_end = {0};
                if (sink_profile) clock_gettime(CLOCK_THREAD_CPUTIME_ID, &cpu_begin);
                mix_started = void_monotonic_ns();
                produced = ss_fmod_produce();
                if (sink_profile) clock_gettime(CLOCK_THREAD_CPUTIME_ID, &cpu_end);
                void_machine_leave();
                if (sink_profile && produced) {
                    uint64_t done = void_monotonic_ns();
                    void_log("[ss-audio] block end_ns=%llu wall_ms=%.3f wait_ms=%.3f gap_ms=%.3f inner_wait_ms=%.3f cpu_ms=%.3f",
                        (unsigned long long)done, (done-mix_at)/1e6,
                        (mix_at-wait_at)/1e6, last_block_at ? (done-last_block_at)/1e6 : 0.0,
                        (void_lock_wait_ns()-inner_wait_at)/1e6,
                        (cpu_end.tv_sec-cpu_begin.tv_sec)*1e3 + (cpu_end.tv_nsec-cpu_begin.tv_nsec)/1e6);
                    last_block_at = done;
                }
                if (sink_profile) { lock_wait_ns += mix_at-wait_at; mix_ns += void_monotonic_ns()-mix_at; ++attempts; blocks += produced != 0; }
            }
            if (!stream && now - null_at >= 10000000ull) {
                int16_t discard[SS_AUDIO_BLOCK*6]; mix(discard, SS_AUDIO_BLOCK); null_at = now;
            }
        } else null_at = now;
        /* Refill promptly, releasing the machine between every block, but leave the guest threads that feed the mix their
         * time: the engine ring is refilled every 5 ms. */
        if (produced) {
            uint64_t spent = void_monotonic_ns() - mix_started, gap = ss_fmod_mix_gap_ns();
            if (spent < gap) nanosleep(&(struct timespec){ 0, (long)(gap - spent) }, NULL);
            continue;
        }
        rest(pause, ahead);
    }
    return NULL;
}
static void start_once(void)
{
    const char *profile = getenv("SS_FRAME_LOG"), *pcm = getenv("SS_FMOD_DSP_STATS");
    sink_profile = profile && !strcmp(profile, "1");
    pcm_profile = pcm && !strcmp(pcm, "1");
    pthread_t thread;
    if (pthread_create(&thread, NULL, worker, NULL)) void_fatal("native audio worker creation failed");
    pthread_detach(thread);
}
void ss_audio_start(void) { pthread_once(&once, start_once); }
