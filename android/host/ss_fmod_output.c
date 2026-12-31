/* Adapted from BioShock's output-description seam. Offsets are FMOD 4.28.9,
 * not BioShock's older 0x90-byte description. Original DSP/mixer stays lifted. */
#include "host.h"
#include "ss_audio.h"
#include "ss_fmod_downmix.h"
#include <time.h>
#include <math.h>
#include <string.h>
#include <strings.h>
#include <stdatomic.h>
#include <unistd.h>
#include <sys/sysinfo.h>
#include <stdio.h>

#define FIFO 32768u
static _Atomic uint32_t lead_frames = 9600u;
_Static_assert(FIFO > 28800u + 2048u, "ring must hold lead plus one expanded producer block");
/* Each frame holds the fold-down followed by FL FR FC LFE BL BR.
 * Both versions stay queued so route changes need no producer reset. */
#define RING_CHANNELS 8u
static int16_t pcm[FIFO * RING_CHANNELS];
static _Atomic uint64_t written, played;
static uint32_t recovery_frames;
static uint32_t state, channels, scratch;
static _Atomic int running, ready;
static _Atomic int producing;
static uint64_t errors;
static uint32_t producer_block = SS_AUDIO_BLOCK;
static _Atomic uint64_t mix_gap_ns;
static _Atomic uint64_t short_frames, short_callbacks;
static uint64_t produced_blocks;
static uint64_t engine_mixes, engine_starved, limited_frames, boundary_attacks; /* producer thread only */
static uint64_t engine_waits, engine_gave_up;
static uint32_t engine_wait_frames; /* 0: never wait for the engine ring */
static struct ss_fmod_limiter fold_limiter;
static float folded[SS_FMOD_LIMIT_FRAMES * 2], gains[SS_FMOD_LIMIT_FRAMES];
_Static_assert(SS_AUDIO_BLOCK <= SS_FMOD_LIMIT_FRAMES, "limiter must hold a producer block");

/* Immutable after first use; the launcher imports the files-dir override. */
static pthread_once_t profile_once = PTHREAD_ONCE_INIT;
static uint32_t mixer_rate;
static int light_low_ram;
static int music_profile;
static uint32_t max_software_channels;
static void audio_profile_init(void)
{
    long max_khz = 0;
    for (unsigned cpu = 0; cpu < 256; ++cpu) {
        char path[128]; long khz = 0;
        snprintf(path, sizeof path, "/sys/devices/system/cpu/cpu%u/cpufreq/cpuinfo_max_freq", cpu);
        FILE *f = fopen(path, "r");
        if (f) { if (fscanf(f, "%ld", &khz) == 1 && khz > max_khz) max_khz = khz; fclose(f); }
    }
    struct sysinfo info;
    uint64_t ram = sysinfo(&info) == 0 ? (uint64_t)info.totalram * info.mem_unit : 0;
    const char *profile = getenv("SS_AUDIO_PROFILE");
    const char *stats = getenv("SS_FMOD_DSP_STATS");
    music_profile = stats && !strcmp(stats, "1");
    int automatic = !profile || !strcmp(profile, "auto");
    int light = automatic ? ((max_khz && max_khz < 2600000) || (ram && ram < 4ull*1024*1024*1024)) : !strcmp(profile, "light");
    if (!automatic && strcmp(profile, "light") && strcmp(profile, "full")) {
        light = 1; /* Invalid override: prefer audio headroom. */
    }
    const char *cap = getenv("SS_FMOD_MAX_CHANNELS");
    char *end = NULL;
    unsigned long n = cap ? strtoul(cap, &end, 10) : 0;
    if (cap && *cap >= '0' && *cap <= '9' && end && !*end && n >= 8 && n <= 64)
        max_software_channels = (uint32_t)n;
    const char *no_reverb = getenv("SS_FMOD_NO_REVERB");
    void_log("[fmodcpu] profile=%s reverb=%s max_channels=%u",
        light ? "light" : "full", no_reverb && !strcmp(no_reverb, "1") ? "off" : "on",
        (light && ram && ram < 4ull*1024*1024*1024 && (!max_software_channels || max_software_channels > 16u)) ? 16u : max_software_channels);
    light_low_ram = light && ram && ram < 4ull*1024*1024*1024;
    mixer_rate = light ? 24000u : SS_AUDIO_RATE;
    /* Low-end guest/file-I/O bursts exceed 200 ms: keep 600 ms of native PCM. */
    lead_frames = light ? 28800u : 9600u;
    void_log("[audio] profile=%s reason=%s max_khz=%ld ram_mb=%llu mixer_rate=%u lead_frames=%u",
        light ? "light" : "full", automatic ? "cpu-frequency-or-ram" : "override",
        max_khz, (unsigned long long)(ram / (1024*1024)), mixer_rate, lead_frames);
}
uint32_t ss_audio_mixer_rate(void)
{
    pthread_once(&profile_once, audio_profile_init);
    return mixer_rate;
}

/* FMOD virtualizes quieter voices beyond this software-mixing budget. */
uint32_t ss_audio_software_channels(uint32_t requested)
{
    ss_audio_mixer_rate();
    uint32_t effective = light_low_ram && requested > 16u ? 16u : requested;
    return max_software_channels && effective > max_software_channels ? max_software_channels : effective;
}

/* Called only by the native control/producer thread, with the guest machine.
 * FMOD's state+4 readfrommixer callback is installed by SystemI before init. */
/* Advisory only: lifecycle can change before the worker gets the machine.
 * Do not read guest pointers here. The authoritative checks remain below. */
int ss_fmod_needs_produce(uint32_t *ahead)
{
    *ahead = 0;
    if (!atomic_load_explicit(&running, memory_order_acquire) ||
        !atomic_load_explicit(&ready, memory_order_acquire)) return 0;
    uint64_t publish = atomic_load_explicit(&written, memory_order_acquire);
    uint64_t consumed = atomic_load_explicit(&played, memory_order_acquire);
    /* A concurrent consume/reset can make this snapshot inconsistent; unsigned
     * underflow just defers the advisory retry to the next 2 ms poll. */
    uint64_t level = publish - consumed;
    uint32_t lead = atomic_load_explicit(&lead_frames, memory_order_relaxed);
    if (level >= lead && level < FIFO) *ahead = (uint32_t)(level - lead);
    return level < lead;
}

/* A read-only sample on the guest worker, never the AAudio callback. No
 * getState/isPlaying calls here: some FMOD getters also retire voices. */
static uint32_t music_object(uint32_t address, uint32_t size)
{
    return address && !(address & 3) && void_vm_readable(address, size) ? address : 0;
}

/* 8659C0(Level, 0) releases the sound bank but leaves its name in the
 * sole Level slot. 86DC10 checks only that name, so 8662F0 discards a
 * later request for the released bank. Reject only a stale cache hit.
 * 869766 records the byte count; 869F71 clears the FMOD handle. */
void ss_audio_bank_cached(void (*lifted)(void))
{
    uint32_t group = g_ecx;
    lifted();
    /* 8663AB tests AL. Preserve the upper bytes and all other registers. */
    if ((g_eax & 255) != 1 || MEM32(group+0x124) || MEM32(group+0x134) != 1) return;
    uint32_t slot = music_object(MEM32(group+0x128), 0x648);
    if (!slot || slot == group+0x12c || !MEM8(slot+0x641)) return;
    uint32_t banks = MEM32(slot+0x630), bytes = MEM32(slot+0x63c), handle = MEM32(slot+0x644);
    /* 868A50 preallocates this slot. The descriptor at +90 has a
     * count at +5A0 and a per-bank streaming flag at +88. */
    int stale = MEM8(slot+0x640) && banks == 1 && !MEM8(slot+0x118) && bytes && !handle;
    if (stale) {
        MEM8(slot+0x641) = 0;
        g_eax &= ~255u;
    }
    if (music_profile)
        void_log("[music-project] slot=%08x fixed=%u banks=%u stream=%u bytes=%u handle=%08x stale=%d",
            slot, MEM8(slot+0x640), banks, MEM8(slot+0x118), bytes, handle, stale);
}

/* Folded event CRCs from 5317C0. Sample only under SS_FMOD_DSP_STATS. */
static void music_catalog(void)
{
    static const uint32_t keys[5] = {0x3da10c3d,0xa4a85d87,0xd3af6d11,0x4dcbf8b2,0x3accc824};
    uint32_t catalog = music_object(MEM32(0xd84e28), 0x18);
    uint32_t n = catalog ? MEM32(catalog+12) : 0;
    uint32_t table = n && n <= 65536 ? music_object(MEM32(catalog+16), n*8) : 0;
    uint32_t present = 0;
    for (uint32_t i = 0; table && i < n; ++i) {
        uint32_t key = MEM32(table+8*i);
        for (unsigned j = 0; j < 5; ++j)
            if (key == keys[j]) present |= 1u << j;
    }
    void_log("[music-catalog] catalog=%08x entries=%u present=%02x", catalog, n, present);
}

/* The engine synthesiser (8A0C40) writes a ring of 3 x 512 frames at 44.1 kHz, which a guest thread refills every 5 ms.
 * Its reader 86A3C0 (state at engine+3E04) sets byte 92 when the ring ran empty and then gives silence until the ring is
 * full again: the crackle of a 24 kHz mixer that took 1024 frames (1882 engine frames) at once. */
static uint32_t engine_reader(unsigned i)
{
    uint32_t manager = MEM32(0xd7fbec);
    uint32_t engine = manager ? music_object(manager + 0x5dc010 + i * 0x4170, 0x4170) : 0;
    return engine && MEM8(engine + 0x4168) ? music_object(MEM32(engine + 0x3e04), 0x80) : 0;
}

static void engine_ring_sample(void)
{
    for (unsigned i = 0; i < 4; ++i) {
        uint32_t reader = engine_reader(i);
        if (reader) { ++engine_mixes; engine_starved += MEM8(reader + 92) != 0; }
    }
}

/* FMOD reads the engine 1024 frames at a time, with the block sizes of init() at most once per mix. The ring counts as empty
 * (byte 92) as soon as its last part was taken, so a mix must start with all three parts full: +78 counts the empty ones. */
static int engine_ready(uint32_t reader)
{
    return !MEM8(reader + 92) && !MEM32(reader + 0x78);
}

/* The refill thread is an ordinary game thread and can be late by more than the gap between two mixes. The queue holds 200 or
 * 600 ms of finished sound, so the mix waits for it while enough is left. If that did not help (nobody refills: a pause, a
 * load), mix without waiting until the ring was seen ready again. */
static int engine_wait(uint32_t queued)
{
    static int late, gave_up;
    int ready = 1;
    if (!engine_wait_frames) return 0;
    for (unsigned i = 0; ready && i < 4; ++i) {
        uint32_t reader = engine_reader(i);
        if (reader) ready = engine_ready(reader);
    }
    if (ready) { late = gave_up = 0; return 0; }
    if (gave_up) return 0;
    if (queued < engine_wait_frames) { gave_up = 1; ++engine_gave_up; return 0; }
    if (!late) { late = 1; ++engine_waits; }
    return 1;
}

/* The race music takes a new layer only after something muted it (83D6F0: crash or takedown camera, pause, power play), not at
 * the lap line. One line per change, so that a log shows which of the two happened. */
static void music_layer_trace(void)
{
    static int last[7];
    uint32_t m = music_object(MEM32(0xd775b0), 0xd0);
    if (!m) return;
    int now[7] = { (int)MEM32(m+0xb0), (int)MEM32(m+0x78), (int)MEM32(m+0x9c), (int)MEM32(m+0x98),
                   MEM8(m+0xa8), MEM8(m+0x28), MEM32(m+0x30) != 0 };
    if (!memcmp(now, last, sizeof now)) return;
    memcpy(last, now, sizeof now);
    void_log("[music-layer] at %.1f s: state=%d lap=%d want=%d playing=%d armed=%d crashcam=%d event=%d elite=%d",
        void_monotonic_ns() / 1e9, now[0], now[1], now[2], now[3], now[4], now[5], now[6], MEM8(m+0x82));
}

uint64_t ss_fmod_mix_gap_ns(void) { return atomic_load_explicit(&mix_gap_ns, memory_order_relaxed); }

/* Producer thread. */
void ss_fmod_faults(struct ss_fmod_faults *f)
{
    *f = (struct ss_fmod_faults){ produced_blocks, atomic_load_explicit(&short_frames, memory_order_relaxed),
        atomic_load_explicit(&short_callbacks, memory_order_relaxed), engine_mixes, engine_starved, limited_frames, boundary_attacks,
        engine_waits, engine_gave_up };
}

static void music_sample(const int16_t *src, unsigned samples)
{
    static uint64_t next, energy, count;
    for (unsigned i = 0; i < samples; i++) energy += (uint32_t)(src[i] * src[i]);
    count += samples;
    uint64_t now = void_monotonic_ns();
    if (now < next) return;
    next = now + 500000000ull;
    double rms = count ? sqrt((double)energy / count) / 32768.0 : 0;
    energy = count = 0;

    /* 83DBB0 dispatches the music command. 83D520 counts down to 83CBE0,
     * which obtains one of five FrontEndMenu layers from the 8A4D20 pool. */
    uint32_t m = music_object(MEM32(0xd775b0), 0xd0);
    if (!m) return;
    if (MEM32(m+0xb0) == 2) music_catalog();
    uint32_t sound = music_object(MEM32(0xd774a4), 0xc1);
    uint32_t pool = music_object(MEM32(0xd89c94), 0x538c);
    uint32_t layer = MEM32(m+0x64), voice = layer < 5 ? music_object(MEM32(m+0x48+4*layer), 0x284) : 0;
    uint32_t event = voice ? music_object(MEM32(voice+8), 0x10) : 0;
    void_log("[music] ms=%llu rms=%.5f cmd=%d/%d/%d layer=%d/%d timers=%.3f/%.3f armed=%u/%u layers=%08x,%08x,%08x,%08x,%08x credits=%08x race=%08x/%08x/%08x free=%d",
        (unsigned long long)(now/1000000), rms, (int)MEM32(m+0xb0), (int)MEM32(m+0xb4), (int)MEM32(m+0xb8),
        (int)layer, (int)MEM32(m+0x68), MEMF(m+0x6c), MEMF(m+0x70), MEM8(m+0x74), MEM8(m+0x75),
        MEM32(m+0x48), MEM32(m+0x4c), MEM32(m+0x50), MEM32(m+0x54), MEM32(m+0x58),
        MEM32(m+0x44), MEM32(m+0x30), MEM32(m+0x34), MEM32(m+0x38), pool ? (int)MEM32(pool+0x5388) : -1);
    /* FMOD 4.28.9: 1001F431 walks the System list, 1000BB3D maps the
     * handle to a channel, 1006A5F5 / 1001C68B expose group and parent.
     * Pause/mute bits are from 1000C92D / 1000D522 and 1000ACDA / 1000AD63. */
    uint32_t box = music_object(MEM32(0x100ec294), 8);
    uint32_t mem = box ? music_object(MEM32(box+4), 0x144) : 0;
    if (mem)
        void_log("[music-memory] current=%u peak=%u alloc=%08x/%08x/%08x",
            MEM32(mem+0x1c), MEM32(mem+0x120), MEM32(mem+0x138), MEM32(mem+0x13c), MEM32(mem+0x140));
    uint32_t head = box ? music_object(MEM32(box), 12) : 0;
    uint32_t sys = head && MEM32(head+8) >= 8 ? music_object(MEM32(head+8)-8, 0x160) : 0;
    uint32_t n = sys && sys != head ? MEM32(sys+0x158) : 0;
    uint32_t table = n && n <= 4096 ? music_object(MEM32(sys+0x15c), n*0x1c8) : 0;
    unsigned live = 0, paused = 0, muted = 0, tagged = 0;
    for (uint32_t i = 0; table && i < n; ++i) {
        uint32_t ch = table + 0x1c8*i;
        if (!MEM32(ch+0x3c)) continue;
        uint32_t bits = MEM32(ch+0x80);
        ++live; paused += bits & 1; muted += (bits >> 1) & 1;
        uint32_t group = MEM32(ch+0x98);
        unsigned pause = 0, mute = 0, music = 0;
        float volume = MEMF(ch+0xd8);
        for (unsigned j = 0; j < 10 && music_object(group, 0x62); ++j) {
            pause |= (unsigned)!!MEM8(group+0x61) << j;
            mute |= (unsigned)!!MEM8(group+0x60) << j;
            volume *= MEMF(group+0x40);
            uint32_t name = MEM32(group+0x3c);
            if (name && void_vm_readable(name, 5) && !strncasecmp((const char *)GPTR(name), "music", 5))
                music = group;
            group = MEM32(group+0x24);
        }
        if (music && ++tagged <= 5)
            void_log("[music] ch=%08x bits=%08x group=%08x paused=%x mute=%x gain=%.5f priority=%u",
                MEM32(ch+0x7c), bits, music, pause, mute, volume, MEM32(ch+0x88));
    }
    void_log("[music] voice=%08x event=%08x id=%08x gain=%.4f gates=%d/%d/%d aux=%d/%d local_pause=%d channels=%u/%u paused=%u mute=%u music=%u",
        voice, event, event ? MEM32(event+12) : 0, voice ? MEMF(voice+0x278) : 0.0,
        sound ? MEM8(sound+0xc0) : -1, voice ? MEM8(voice+0x282) : -1, voice ? MEM8(voice+0x283) : -1,
        MEM8(0xd89cb0), MEM8(0xd89ca8), voice ? MEM8(voice+0x9a) : -1, live, n, paused, muted, tagged);
}

int ss_fmod_produce(void)
{
    if (!running || !state || !scratch) return 0;
    /* SPSC indices: release/acquire publication protects the PCM slots.
     * The producer never needs the real-time callback's mutex. */
    uint64_t publish = atomic_load_explicit(&written, memory_order_relaxed);
    uint64_t level = publish - atomic_load_explicit(&played, memory_order_acquire);
    uint64_t shorts = atomic_load_explicit(&short_frames, memory_order_relaxed);
    uint64_t underflows = atomic_load_explicit(&short_callbacks, memory_order_relaxed);
    static int profile = -1;
    static uint64_t report_at, report_blocks, report_shorts, report_underflows, cpu_ns;
    static uint64_t limited, deep, measured_frames, rails;
    static double square_sum;
    static float fold_peak, output_peak, lfe_peak;
    if (profile < 0) { const char *s = getenv("SS_FRAME_LOG"); profile = s && !strcmp(s, "1"); }
    if (profile) {
        uint64_t now = void_monotonic_ns();
        if (!report_at) { report_at = now; report_blocks = produced_blocks; report_shorts = shorts; report_underflows = underflows; }
        if (now - report_at >= 1000000000ull) {
            void_log("[ss-audio] producer block=%u mixes=%.1f/s queued=%llu short_frames=%llu underflow_callbacks=%llu",
                producer_block, (produced_blocks-report_blocks)*1e9/(now-report_at),
                (unsigned long long)level, (unsigned long long)(shorts-report_shorts),
                (unsigned long long)(underflows-report_underflows));
            void_log("[ss-audio] mixer cpu_ms_per_s=%.3f fold_peak=%.5f output_peak=%.5f lfe_peak=%.5f limited=%llu deep=%llu frames=%llu rms=%.6f upstream_rails=%llu",
                cpu_ns * 1e3 / (now-report_at), fold_peak / 32768.f, output_peak / 32768.f,
                lfe_peak / 32768.f, (unsigned long long)limited, (unsigned long long)deep,
                (unsigned long long)measured_frames, measured_frames ? sqrt(square_sum / (2.0 * measured_frames)) / 32768.0 : 0.0,
                (unsigned long long)rails);
            cpu_ns=0; fold_peak=output_peak=lfe_peak=0; limited=deep=measured_frames=rails=0; square_sum=0;
            report_at=now; report_blocks=produced_blocks; report_shorts=shorts; report_underflows=underflows;
        }
    }
    if (level >= lead_frames || engine_wait((uint32_t)level)) return 0;
    ++produced_blocks;
    atomic_store(&producing, 1);
    uint32_t args[3] = {state, scratch, producer_block};
    uint32_t reader = MEM32(state + 4);
    struct timespec cpu_start, cpu_end;
    if (profile) clock_gettime(CLOCK_THREAD_CPUTIME_ID, &cpu_start);
    if (!reader || void_call_guest(reader, 3, args, 1)) {
        memset(GPTR(scratch), 0, producer_block * channels * 2);
        if (++errors <= 4) void_log("[ss-audio] FMOD readfrommixer failed");
    }
    int16_t *src = GPTR(scratch);
    engine_ring_sample();
    music_layer_trace();
    if (music_profile) music_sample(src, producer_block * channels);
    const char *test = getenv("SS_AUDIO_CHANNEL_TEST");
    if (test && !strcmp(test, "1")) {
        static uint64_t test_frames;
        static unsigned last_channel = 99;
        static const char *const labels[] = {"FL", "FR", "FC", "LFE", "BL", "BR"};
        for (unsigned i = 0; i < producer_block; ++i, ++test_frames) {
            unsigned channel = (unsigned)(test_frames / mixer_rate % channels);
            if (channel != last_channel) {
                void_log("[ss-audio] channel-test channel=%u name=%s", channel, channel < 6 ? labels[channel] : "extra");
                last_channel = channel;
            }
            for (unsigned c = 0; c < channels; ++c)
                src[i * channels + c] = c == channel ? (int16_t)(3276.f * sinf(6.28318530718f * (channel == 3 ? 80.f : 440.f) * (test_frames % mixer_rate) / mixer_rate)) : 0;
        }
    }
    /* Single producer: fill only unpublished slots, then publish with release ordering. 
     * lead_frames + maximum expanded block < FIFO; readable PCM cannot overlap.
     * Stop/close wait for producing before resetting indices or freeing scratch. */
    unsigned repeat = SS_AUDIO_RATE / mixer_rate;
    if (channels > 2) {
        for (unsigned i = 0; i < producer_block; ++i) {
            ss_fmod_fold_stereo(src + i * channels, channels, &folded[2*i], &folded[2*i+1]);
            if (profile) {
                float peak = fmaxf(fabsf(folded[2*i]), fabsf(folded[2*i+1]));
                if (peak > fold_peak) fold_peak = peak;
            }
        }
        ss_fmod_limiter_block_gains(&fold_limiter, folded, producer_block, mixer_rate, gains);
        limited_frames += fold_limiter.limited; boundary_attacks += fold_limiter.boundary_attacks;
        if (profile) { limited += fold_limiter.limited; deep += fold_limiter.deep; }
    }
    for (unsigned i = 0; i < producer_block; ++i) {
        float l, r;
        if (channels > 2) { l = folded[2*i]; r = folded[2*i+1]; }
        else ss_fmod_fold_stereo(src + i * channels, channels, &l, &r);
        int16_t left = (int16_t)l, right = (int16_t)r;
        if (profile) {
            square_sum += (double)l * l + (double)r * r; ++measured_frames;
            for (unsigned c = 0; c < channels; ++c) rails += src[i * channels + c] == 32767 || src[i * channels + c] == -32768;
            float peak = fmaxf(fabsf(l), fabsf(r));
            if (channels <= 2 && peak > fold_peak) fold_peak = peak;
            peak = fmaxf(fabsf((float)left), fabsf((float)right));
            if (peak > output_peak) output_peak = peak;
            if (channels > 3 && fabsf((float)src[i * channels + 3]) > lfe_peak)
                lfe_peak = fabsf((float)src[i * channels + 3]);
        }
        /* Causal linear 2x interpolation. History survives block boundaries. */
        int16_t values[RING_CHANNELS] = {left, right, 0};
        for (unsigned c = 0; c < 6 && c < channels; ++c)
            values[c+2] = channels > 2 ? (int16_t)(src[i * channels + c] * gains[i]) : (c ? right : left);
        unsigned at = (unsigned)(publish % FIFO) * RING_CHANNELS;
        if (repeat == 2) {
            unsigned prev = (unsigned)((publish + FIFO - 1) % FIFO) * RING_CHANNELS;
            for (unsigned c = 0; c < RING_CHANNELS; ++c)
                pcm[at+c] = publish ? ((int32_t)pcm[prev+c] + values[c]) / 2 : values[c];
            ++publish;
            at = (unsigned)(publish % FIFO) * RING_CHANNELS;
        }
        for (unsigned c = 0; c < RING_CHANNELS; ++c) pcm[at+c] = values[c];
        ++publish;
    }
    if (profile) {
        clock_gettime(CLOCK_THREAD_CPUTIME_ID, &cpu_end);
        cpu_ns += (uint64_t)((cpu_end.tv_sec-cpu_start.tv_sec)*1000000000ll + cpu_end.tv_nsec-cpu_start.tv_nsec);
    }
    atomic_store_explicit(&written, publish, memory_order_release);
    atomic_store(&producing, 0);
    return 1;
}

/* Native callback, ss_audio_mutex held. No guest calls. */
void ss_fmod_mix(int32_t *out, uint32_t frames, uint32_t output_channels)
{
    uint64_t read = atomic_load_explicit(&played, memory_order_relaxed);
    uint64_t level = atomic_load_explicit(&written, memory_order_acquire) - read;
    uint32_t n = level < frames ? (uint32_t)level : frames;
    atomic_fetch_add_explicit(&short_frames, frames - n, memory_order_relaxed);
    if (n < frames) atomic_fetch_add_explicit(&short_callbacks, 1, memory_order_relaxed);
    for (uint32_t i = 0; i < n; ++i) {
        unsigned at = (unsigned)((read + i) % FIFO) * RING_CHANNELS + (output_channels == 6 ? 2 : 0);
        /* Fade the final 5 ms already queued before exhaustion, and the first
         * 5 ms after recovery. Empty frames remain empty and counted above. */
        uint32_t gain = level-i-1 < 240u ? (uint32_t)(level-i-1) : 240u;
        if (recovery_frames) {
            uint32_t rise = 240u - recovery_frames--;
            if (rise < gain) gain = rise;
        }
        for (unsigned c = 0; c < output_channels; ++c)
            out[output_channels*i+c] += (int32_t)pcm[at+c] * (int32_t)gain / 240;
    }
    if (level <= frames) recovery_frames = 240u;
    atomic_store_explicit(&played, read + n, memory_order_release);
}

static void drivers(void) { if (ARG(1)) MEM32(ARG(1)) = 1; g_eax = ARG(1) ? 0 : 37; g_esp += 12; }
static void driver_info(void)
{
    uint32_t dst = ARG(2), n = ARG(3), guid = ARG(4);
    const char *name = "Android AAudio";
    if (dst && n) { size_t len = strlen(name); if (len >= n) len = n - 1; memcpy(GPTR(dst), name, len); MEM8(dst+len) = 0; }
    if (guid) memset(GPTR(guid), 0, 16);
    g_eax = ARG(1) ? 37 : 0; g_esp += 24;
}
/* getdrivercaps_ex(state,id,caps,min,max,mode,speakers,hw2d,hw3d). */
static void caps(void)
{
    static const uint32_t values[7] = {0x12, 4000, 192000, 2, 2, 0, 0};
    for (unsigned i = 0; i < 7; ++i) if (ARG(i+2)) MEM32(ARG(i+2)) = values[i];
    g_eax = ARG(1) ? 37 : 0; g_esp += 40;
}
/* init_ex(state,driver,flags,rate*,channels,format*,speakermode*,
 *         dsplen,dspnum,hw2d,hw3d,extra): observed call at 0x1002849C. */
static void init(void)
{
    uint32_t s = ARG(0), rate = ARG(3), count = ARG(4), format = ARG(5);
    if (state || !s || !rate || !format || !count || count > 8) { g_eax = 62; g_esp += 52; return; }
    const char *block = getenv("SS_FMOD_BLOCK");
    ss_audio_mixer_rate();
    /* One mix may take at most 1024 of the 1536 frames in the game's engine ring (engine_ring_sample), and the guest thread
     * that refills it sleeps 5 ms: a mix right after another finds the ring empty. Switch "1024": as in 0.3. */
    int old = block && !strcmp(block, "1024");
    producer_block = block && !strcmp(block, "480") ? SS_AUDIO_BLOCK : !old && mixer_rate < SS_AUDIO_RATE ? 512 : 1024;
    /* 5 ms of sleep and the synthesis of two parts, with room for a slow core; a block is 21 ms of sound (480: 10 ms). */
    unsigned gap_ms = old ? 0 : producer_block == SS_AUDIO_BLOCK ? 8 : 12;
    atomic_store_explicit(&mix_gap_ns, gap_ms * 1000000ull, memory_order_relaxed);
    engine_wait_frames = old ? 0 : mixer_rate / 10; /* 100 ms of the queue stay untouched */
    if (!scratch) scratch = void_galloc(producer_block * 8 * 2);
    if (!scratch) { g_eax = 44; g_esp += 52; return; }
    state = s; channels = count; errors = 0;
    ss_fmod_limiter_reset(&fold_limiter);
    MEM32(rate) = mixer_rate; MEM32(format) = 2;
    pthread_mutex_lock(&ss_audio_mutex); written = played = 0; recovery_frames = 0; pthread_mutex_unlock(&ss_audio_mutex);
    atomic_store_explicit(&ready, 1, memory_order_release);
    ss_audio_start();
    void_log("[ss-audio] FMOD native output: %u Hz PCM16, %u channels, DSP %u x %u, block %u, gap %u ms", mixer_rate, count, ARG(7), ARG(8),
        producer_block, gap_ms);
    g_eax = 0; g_esp += 52;
}
static void start(void) { running = 1; g_eax = 0; g_esp += 8; }
static void stop_producer(void)
{
    running = 0;
    /* A guest DSP/file read may have released the machine. Let it finish
     * before close frees scratch or FMOD destroys its Output object. */
    if (atomic_load(&producing)) {
        void_blocking_begin();
        while (atomic_load(&producing)) usleep(1000);
        void_blocking_end();
    }
}
static void stop(void) { stop_producer(); g_eax = 0; g_esp += 8; }
static void close_output(void)
{
    stop_producer();
    atomic_store_explicit(&ready, 0, memory_order_release);
    state = 0;
    ss_fmod_limiter_reset(&fold_limiter);
    pthread_mutex_lock(&ss_audio_mutex); written = played = 0; recovery_frames = 0; pthread_mutex_unlock(&ss_audio_mutex);
    if (scratch) { void_gfree(scratch); scratch = 0; }
    g_eax = 0; g_esp += 8;
}
static void update(void) { g_eax = 0; g_esp += 8; }
static void handle(void) { if (ARG(1)) MEM32(ARG(1)) = 0; g_eax = 0; g_esp += 12; }

void ss_fmod_description(void)
{
    static uint32_t desc;
    if (!desc) {
        desc = void_galloc(0xA4);
        if (!desc) void_fatal("FMOD native output description allocation failed");
        memset(GPTR(desc), 0, 0xA4);
        MEM32(desc) = void_gstrdup("FMOD SplitSecond AAudio Output");
        MEM32(desc+4) = 0x10100;
        MEM32(desc+8) = 0; /* nonpolled: native producer calls readfrommixer */
        MEM32(desc+0x0C) = void_thunk(drivers, "ss_fmod_drivers");
        MEM32(desc+0x54) = void_thunk(driver_info, "ss_fmod_driver_info");
        MEM32(desc+0x5C) = void_thunk(caps, "ss_fmod_caps_ex");
        MEM32(desc+0x60) = void_thunk(init, "ss_fmod_init_ex");
        MEM32(desc+0x64) = void_thunk(start, "ss_fmod_start");
        MEM32(desc+0x68) = void_thunk(stop, "ss_fmod_stop");
        MEM32(desc+0x1C) = void_thunk(close_output, "ss_fmod_close");
        MEM32(desc+0x20) = void_thunk(update, "ss_fmod_update");
        MEM32(desc+0x24) = void_thunk(handle, "ss_fmod_handle");
        MEM32(desc+0x40) = 6; /* replace built-in DSOUND selection, no DS object */
        MEM32(desc+0x44) = 0; /* plain FMOD Output, no hardware sample callbacks */
    }
    g_eax = desc; g_esp += 4; /* cdecl factory */
}
