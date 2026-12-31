/* copied from crashday/android/host/android_main.c 2026-12-05, adapted for split_second_pc */
#ifdef CRASHDAY_ANDROID_APP
#define _GNU_SOURCE
#include "host.h"
#include "ss_online.h"
#include "input.h"
extern int void_input_debug_enabled(void);
extern void void_input_configure_debug(void);
#include "cdr_renderer.h"
#include "frame_times.h"
#include <android/native_window.h>
#include <android/native_window_jni.h>
#include <dlfcn.h>
#include <errno.h>
#include <jni.h>
#include <limits.h>
#include <math.h>
#include <fcntl.h>
#include <string.h>
#include <stdatomic.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

int crashday_game_main(const char *, const char *, const char *, int);
static ANativeWindow *window;
static pthread_mutex_t window_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t window_cond = PTHREAD_COND_INITIALIZER;
static uint32_t window_serial;
static uint32_t window_acked;
static pthread_cond_t window_ack_cond;
static pthread_once_t window_ack_once = PTHREAD_ONCE_INIT;
static void init_window_ack(void)
{
    pthread_condattr_t attr;
    pthread_condattr_init(&attr);
    pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
    pthread_cond_init(&window_ack_cond, &attr);
    pthread_condattr_destroy(&attr);
}
static int display_width, display_height, game_started, game_result = INT_MIN, frame_ready, launcher_ready;
/* ready bit 8, editor bit 4, scene bits 0..3: one coherent generation. */
static _Atomic uint32_t ss_ui_snapshot;
static PortFrameTimes hud_frames = PORT_FRAME_TIMES_INIT;
static int hud_enabled;
static pthread_mutex_t gpu_lock = PTHREAD_MUTEX_INITIALIZER;
static char hud_gpu[384];
static float selected_fps = 60;   /* the default frame limit of the port (GameActivity.DEFAULT_FPS) */
static int launcher_fps_configured;
static int aspect_correction = 1, instant_steering, digital_steering;

double crashday_world_aspect_numerator(void)
{
    return __atomic_load_n(&aspect_correction, __ATOMIC_ACQUIRE) ? .75 : .85;
}

JNIEXPORT void JNICALL Java_org_splitsecond_port_GameActivity_nativeAspectCorrection(JNIEnv *env, jclass type, jboolean value)
{
    (void)env; (void)type;
    __atomic_store_n(&aspect_correction, value != 0, __ATOMIC_RELEASE);
}

JNIEXPORT void JNICALL Java_org_splitsecond_port_GameActivity_nativeInstantSteering(JNIEnv *env, jclass type, jboolean value)
{
    (void)env; (void)type;
    extern void void_input_steering_setting(int,int);
    void_input_steering_setting(1,value);
}

JNIEXPORT void JNICALL Java_org_splitsecond_port_GameActivity_nativeSteeringDigital(JNIEnv *env, jclass type, jboolean value)
{
    (void)env; (void)type;
    extern void void_input_steering_setting(int,int);
    void_input_steering_setting(0,value);
}

JNIEXPORT jint JNICALL Java_org_splitsecond_port_GameActivity_nativeRumble(JNIEnv *env, jclass type, jboolean clear)
{
    (void)env; (void)type;
    extern uint32_t void_input_rumble(int, int);
    if (clear) void_input_rumble(1, 1);
    return (jint)void_input_rumble(0, clear);
}

/* Player 2 of the split screen. */
JNIEXPORT jint JNICALL Java_org_splitsecond_port_GameActivity_nativeRumbleSecond(JNIEnv *env, jclass type)
{
    (void)env; (void)type;
    extern uint32_t void_input_rumble(int, int);
    return (jint)void_input_rumble(1, 0);
}

JNIEXPORT void JNICALL Java_org_splitsecond_port_GameActivity_nativeUpscaler(JNIEnv *env, jclass type, jint value)
{
    (void)env; (void)type;
    if (!game_started) setenv("CRASHDAY_UPSCALER", value == 1 ? "fsr1" : "off", 1);
}

JNIEXPORT jint JNICALL Java_org_splitsecond_port_GameActivity_nativeUpscalerStatus(JNIEnv *env, jclass type)
{
    (void)env; (void)type;
    extern int d3d_gl_upscaler_status(void);
    return d3d_gl_upscaler_status();
}
static float selected_refresh = 60;
static uint32_t display_rates[32] = {60}, display_rate_count = 1;
static float display_max_refresh = 60;
static uint32_t refresh_request;

uint32_t void_android_refresh_rate(int index)
{
    pthread_mutex_lock(&window_lock);
    uint32_t rate = index < 0 ? (uint32_t)lroundf(selected_refresh) :
        (uint32_t)index < display_rate_count ? display_rates[index] : 0;
    pthread_mutex_unlock(&window_lock);
    return rate;
}

uint32_t void_android_refresh_count(void)
{
    pthread_mutex_lock(&window_lock);
    uint32_t count = display_rate_count;
    pthread_mutex_unlock(&window_lock);
    return count;
}

void void_android_request_refresh(uint32_t rate)
{
    pthread_mutex_lock(&window_lock);
    for (uint32_t i = 0; i < display_rate_count; ++i) if (display_rates[i] == rate) {
        selected_refresh = rate; /* SDL reads the new mode before the UI thread applies it. */
        __atomic_store_n(&refresh_request, rate, __ATOMIC_RELEASE);
    }
    pthread_mutex_unlock(&window_lock);
}

JNIEXPORT jint JNICALL Java_org_splitsecond_port_GameActivity_nativeRefreshRequest(JNIEnv *env, jclass type)
{
    (void)env; (void)type;
    return (jint)__atomic_exchange_n(&refresh_request, 0, __ATOMIC_ACQ_REL);
}

JNIEXPORT void JNICALL Java_org_splitsecond_port_GameActivity_nativeDisplayRates(JNIEnv *env, jclass type, jfloatArray rates, jfloat selected)
{
    (void)type;
    if (!rates || !isfinite(selected) || selected < 1 || selected > 1000) return;
    jsize count = (*env)->GetArrayLength(env, rates);
    if (count < 1 || count > 32) return;
    jfloat values[32];
    (*env)->GetFloatArrayRegion(env, rates, 0, count, values);
    if ((*env)->ExceptionCheck(env)) return;
    uint32_t rounded[32], used = 0;
    float max_refresh = 0;
    for (jsize i = 0; i < count; ++i) {
        if (!isfinite(values[i]) || values[i] < 1 || values[i] > 1000) return;
        if (values[i] > max_refresh) max_refresh = values[i];
        uint32_t rate = (uint32_t)lroundf(values[i]);
        if (!used || rounded[used - 1] != rate) rounded[used++] = rate;
    }
    pthread_mutex_lock(&window_lock);
    memcpy(display_rates, rounded, used * sizeof *rounded);
    display_rate_count = used;
    display_max_refresh = max_refresh;
    selected_refresh = selected;
    pthread_mutex_unlock(&window_lock);
}
static int touch_only;
static int menu_debug;
static int cinematic_playing;
static int touch_hud;

float crashday_hud_y(float y, float offset) { return y - (__atomic_load_n(&touch_hud, __ATOMIC_ACQUIRE) ? offset : 0.0f); }

JNIEXPORT void JNICALL Java_org_splitsecond_port_GameActivity_nativeTouchHud(JNIEnv *env, jclass type, jboolean active)
{
    (void)env; (void)type;
    __atomic_store_n(&touch_hud, active != 0, __ATOMIC_RELEASE);
}

static int weapon_hud_mask = -1;
static float weapon_hud_anchors[6];

JNIEXPORT void JNICALL Java_org_splitsecond_port_GameActivity_nativeWeaponHud(JNIEnv *env, jclass type, jint mask, jfloatArray anchors)
{
    (void)type;
    if (!game_started || !__atomic_load_n(&frame_ready, __ATOMIC_ACQUIRE)) return;
    if (mask < -1 || mask > 3 || !anchors || (*env)->GetArrayLength(env, anchors) != 6) return;
    float values[6];
    (*env)->GetFloatArrayRegion(env, anchors, 0, 6, values);
    if ((*env)->ExceptionCheck(env)) return;
    for (unsigned i = 0; i < 6; ++i) if (!isfinite(values[i]) || values[i] < 0 || values[i] > 1) return;
    for (unsigned i = 0; i < 2; ++i) if (mask >= 0 && (mask & (1 << i)) && values[i * 3 + 2] <= 0) return;
    void_machine_enter();
    memcpy(weapon_hud_anchors, values, sizeof values);
    weapon_hud_mask = mask;
    void_machine_leave();
}

float crashday_weapon_coord(unsigned weapon, unsigned axis, float value, float origin)
{
    if (weapon_hud_mask < 0 || weapon > 1 || axis > 2) return value;
    if (!(weapon_hud_mask & (1 << weapon))) return axis == 2 ? value : -1000;
    uint32_t renderer = MEM32(0x870260u);
    if (!renderer || !void_vm_readable(renderer + 0xE4, 4)) return value;
    float *anchor = weapon_hud_anchors + weapon * 3;
    float scale = anchor[2] * 480 / 25.5999755859375f;
    if (axis == 2) return value * scale;
    float center = axis ? 442.39971923828125f : origin - MEMF(0x808C54u) + MEMF(0x809400u) * .5f;
    float target = anchor[axis] * (axis ? 480 : 640 * MEMF(renderer + 0xE4));
    return (value - center) * scale + target;
}

void crashday_cinematic_active(int active) { cinematic_playing = active; }

/* The views above the game (GameRoot.java), drawn by the GLES renderer into its own frame. */
JNIEXPORT jboolean JNICALL Java_org_splitsecond_port_GameActivity_nativeOverlayImage(JNIEnv *env, jclass type, jobject bitmap, jint fade_ms)
{
    typedef struct { uint32_t width, height, stride; int32_t format; uint32_t flags; } bitmap_info;   /* AndroidBitmapInfo */
    static int (*get_info)(JNIEnv *, jobject, bitmap_info *);
    static int (*lock_pixels)(JNIEnv *, jobject, void **);
    static int (*unlock_pixels)(JNIEnv *, jobject);
    extern int d3d_gl_overlay_image(const void *pixels, uint32_t width, uint32_t height, uint32_t stride, uint32_t fade_ms);
    (void)type;
    if (!bitmap) return d3d_gl_overlay_image(NULL, 0, 0, 0, 0) != 0;
    if (!unlock_pixels) {
        void *lib = dlopen("libjnigraphics.so", RTLD_NOW);
        if (!lib) return 0;
        *(void **)&get_info = dlsym(lib, "AndroidBitmap_getInfo");
        *(void **)&lock_pixels = dlsym(lib, "AndroidBitmap_lockPixels");
        *(void **)&unlock_pixels = dlsym(lib, "AndroidBitmap_unlockPixels");
        if (!get_info || !lock_pixels || !unlock_pixels) { unlock_pixels = NULL; return 0; }
    }
    bitmap_info info;
    void *pixels = NULL;
    if (get_info(env, bitmap, &info) || info.format != 1 /* RGBA_8888 */ || lock_pixels(env, bitmap, &pixels) || !pixels) return 0;
    int ok = d3d_gl_overlay_image(pixels, info.width, info.height, info.stride, (uint32_t)fade_ms);
    unlock_pixels(env, bitmap);
    return ok != 0;
}

JNIEXPORT jboolean JNICALL Java_org_splitsecond_port_GameActivity_nativeOverlayShown(JNIEnv *env, jclass type)
{
    extern int d3d_gl_overlay_shown(void);
    (void)env; (void)type;
    return d3d_gl_overlay_shown() != 0;
}

static uint64_t pause_state;
static float pointer_remainder_x, pointer_remainder_y;
static char game_dir[1024], images_dir[1024], data_dir[1024];

JNIEXPORT void JNICALL Java_org_splitsecond_port_GameActivity_nativeLanguage(JNIEnv *env, jclass type, jstring language)
{
    (void)type;
    if (game_started || !language) return;
    const char *value = (*env)->GetStringUTFChars(env, language, NULL);
    if (!value) return;
    /* The game's LANG numbers 1 to 7; files.c answers the game's question for ssversion.ini with it. */
    static const char *allowed[] = {"english", "french", "italian", "german", "spanish", "russian", "polish"};
    for (unsigned i = 0; i < sizeof allowed / sizeof *allowed; ++i)
        if (!strcmp(value, allowed[i])) {
            char number[4];
            snprintf(number, sizeof number, "%u", i + 1);
            setenv("SS_GAME_LANGUAGE", number, 1);
            break;
        }
    (*env)->ReleaseStringUTFChars(env, language, value);
}

uint64_t void_audio_pause_state(void)
{
    return __atomic_load_n(&pause_state, __ATOMIC_ACQUIRE);
}

/* The simulation's own pause: the activity's, but not while other players are
 * in the session (network.c). They race on, so the game does too, silent and
 * without input; it stops when they are gone. Low bit paused, upper bits
 * generation, like pause_state. */
static uint64_t game_pause_state;
uint64_t void_game_pause_state(void)
{
    return __atomic_load_n(&game_pause_state, __ATOMIC_ACQUIRE);
}

/* Looks at both again; the frame loop asks once per frame. */
int void_android_game_paused(void)
{
    extern int void_net_session_active(void);
    uint64_t want = (void_audio_pause_state() & 1u) && !void_net_session_active() && !ss_online_active();
    uint64_t state = void_game_pause_state();
    while ((state & 1u) != want)
        if (__atomic_compare_exchange_n(&game_pause_state, &state, (state & ~UINT64_C(1)) + 2u + want, 0,
                __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            double at = void_monotonic_ns() / 1e9;
            if (want) void_log("[session] game paused at %.1f s", at);
            else void_log("[session] at %.1f s game %s", at, void_audio_pause_state() & 1u ? "runs on in the background for the other players" : "resumed");
            break;
        }
    return (int)want;
}

void void_android_frame_presented(void)
{
    extern void ss_hangwatch_shown_frame(void);
    ss_hangwatch_shown_frame();
    /* Weak references keep ordinary builds free of LLVM profile runtime work.
     * Training alone polls explicit reset/write requests every 30 frames. */
    extern int __llvm_profile_write_file(void) __attribute__((weak));
    extern void __llvm_profile_set_filename(const char *) __attribute__((weak));
    extern void __llvm_profile_reset_counters(void) __attribute__((weak));
    if (__llvm_profile_write_file && __llvm_profile_set_filename && __llvm_profile_reset_counters) {
        static unsigned profile_frames;
        if (!(++profile_frames % 30)) {
            char request[1200], output[1200];
            snprintf(request, sizeof request, "%s/pgo-reset", void_data_dir());
            if (!access(request, F_OK) && !unlink(request)) {
                __llvm_profile_reset_counters(); void_log("[pgo] counters reset");
            }
            snprintf(request, sizeof request, "%s/pgo-write", void_data_dir());
            if (!access(request, F_OK) && !unlink(request)) {
                snprintf(output, sizeof output, "%s/p5b.profraw", void_data_dir());
                __llvm_profile_set_filename(output);
                void_log("[pgo] write result=%d", __llvm_profile_write_file());
            }
        }
    }
    static int capture_checked;
    static FILE *capture;
    static uint64_t previous, count;
    if (!capture_checked) {
        capture_checked=1;
        /* frame-csv: the CSV alone, without the SS_FRAME_LOG diagnostics
         * (machine-frame, jobwait, audio block lines) that slow the frame. */
        const char *enabled=getenv("SS_FRAME_LOG"), *csv_only=getenv("SS_FRAME_CSV");
        if ((enabled && !strcmp(enabled,"1")) || (csv_only && !strcmp(csv_only,"1"))) {
            char path[1200];snprintf(path,sizeof path,"%s/p2c-frame-times.csv",void_data_dir());
            capture=fopen(path,"wb");if(capture)fputs("frame,time_ns,interval_us\n",capture);
        }
    }
    if (capture) {
        uint64_t now=void_perf_now_ns();++count;
        if(previous)fprintf(capture,"%llu,%llu,%llu\n",(unsigned long long)count,
            (unsigned long long)now,(unsigned long long)((now-previous)/1000));
        previous=now;if(!(count%30))fflush(capture);
    }
    cdr_renderer_presented();   /* the renderer failure policy's first frame (cdr_renderer_failure.c) */
    if (__atomic_load_n(&hud_enabled, __ATOMIC_RELAXED)) port_frame_presented(&hud_frames, void_perf_now_ns());
    __atomic_store_n(&launcher_ready, 0, __ATOMIC_RELEASE);
    if (!__atomic_exchange_n(&frame_ready, 1, __ATOMIC_ACQ_REL)) {
        extern void void_note_first_present(void);
        void_note_first_present();
    }
}

void void_android_gpu_strings(const char *name, const char *driver)
{
    pthread_mutex_lock(&gpu_lock);
    snprintf(hud_gpu, sizeof hud_gpu, "%s\n%s", name ? name : "", driver ? driver : "");
    for (char *c = hud_gpu; *c; ++c) if ((unsigned char)*c >= 0x80) *c = '?';
    pthread_mutex_unlock(&gpu_lock);
}

JNIEXPORT void JNICALL Java_org_splitsecond_port_GameActivity_nativeHudEnabled(JNIEnv *env, jclass type, jboolean enabled)
{
    (void)env; (void)type;
    __atomic_store_n(&hud_enabled, enabled != 0, __ATOMIC_RELAXED);
}

JNIEXPORT jlong JNICALL Java_org_splitsecond_port_GameActivity_nativeFrameTimes(JNIEnv *env, jclass type, jintArray out)
{
    (void)type;
    jint values[PORT_FRAME_TIMES];
    jsize len = out ? (*env)->GetArrayLength(env, out) : 0;
    if (len > PORT_FRAME_TIMES) len = PORT_FRAME_TIMES;
    uint64_t count = port_frame_times(&hud_frames, values, (size_t)len);
    if (len) (*env)->SetIntArrayRegion(env, out, 0, len, values);
    return (jlong)count;
}

JNIEXPORT jstring JNICALL Java_org_splitsecond_port_GameActivity_nativeGpuStrings(JNIEnv *env, jclass type)
{
    (void)type;
    char text[sizeof hud_gpu];
    pthread_mutex_lock(&gpu_lock);
    memcpy(text, hud_gpu, sizeof text);
    pthread_mutex_unlock(&gpu_lock);
    return (*env)->NewStringUTF(env, text);
}

JNIEXPORT jfloat JNICALL Java_org_splitsecond_port_GameActivity_nativeGameFpsLimit(JNIEnv *env, jclass type)
{
    (void)env; (void)type;
    extern float d3d_gl_frame_rate(void);
    return d3d_gl_frame_rate();
}

void void_android_launcher_ready(void)
{
    __atomic_store_n(&launcher_ready, 1, __ATOMIC_RELEASE);
}

void void_android_load_ready(void)
{
    __atomic_store_n(&launcher_ready, 0, __ATOMIC_RELEASE);
}

int void_android_display_size(int *w, int *h)
{
    pthread_mutex_lock(&window_lock);
    *w = display_width;
    *h = display_height;
    pthread_mutex_unlock(&window_lock);
    return *w > 0 && *h > 0;
}

int void_android_render_ready(void)
{
    extern int void_net_session_active(void);
    int paused = void_android_game_paused(), playing = !paused && (void_net_session_active() || ss_online_active());
    pthread_mutex_lock(&window_lock);
    int ready = !paused && (window != NULL || playing);
    pthread_mutex_unlock(&window_lock);
    return ready;
}

void *void_android_window_current(uint32_t *serial, int wait)
{
    pthread_mutex_lock(&window_lock);
    while (wait && !window) pthread_cond_wait(&window_cond, &window_lock);
    *serial = window_serial;
    ANativeWindow *result = window;
    pthread_mutex_unlock(&window_lock);
    return result;
}

void *void_android_window(void)
{
    uint32_t serial;
    return void_android_window_current(&serial, 1);
}

/* A retained snapshot protects EGL creation even after the UI's bounded wait expires. */
_Atomic int void_android_window_waits; /* the render thread waits for the activity's next surface (ss_hangwatch.c) */
void *void_android_window_acquire(uint32_t *serial, int wait)
{
    pthread_mutex_lock(&window_lock);
    int waits = wait && !window;
    if (waits) atomic_fetch_add_explicit(&void_android_window_waits, 1, memory_order_relaxed);
    while (wait && !window) pthread_cond_wait(&window_cond, &window_lock);
    if (waits) atomic_fetch_sub_explicit(&void_android_window_waits, 1, memory_order_relaxed);
    *serial = window_serial;
    ANativeWindow *result = window;
    if (result) ANativeWindow_acquire(result);
    pthread_mutex_unlock(&window_lock);
    return result;
}

void void_android_window_release(void *snapshot)
{
    if (snapshot) ANativeWindow_release((ANativeWindow *)snapshot);
}

void void_android_window_ack(uint32_t serial)
{
    pthread_once(&window_ack_once, init_window_ack);
    pthread_mutex_lock(&window_lock);
    if ((int32_t)(serial - window_acked) > 0) window_acked = serial;
    pthread_cond_broadcast(&window_ack_cond);
    pthread_mutex_unlock(&window_lock);
}

/* Single-player HOME only. The frame loop checks render readiness again
 * after waking. Do not extend sleeps during LAN discovery or a live session. */
static _Atomic int frame_parked;
_Atomic uint32_t void_android_parks;   /* a game that is well parks every 250 ms while it is paused (ss_hangwatch.c) */
int void_android_should_park(void)
{
    extern int void_net_lan_open(void);
    return (void_audio_pause_state() & 1u) && !void_net_lan_open() && !ss_online_active();
}
int void_android_background_wait(unsigned sleep_ms)
{
    if (sleep_ms && !atomic_load_explicit(&frame_parked, memory_order_relaxed)) return 0;
    pthread_once(&window_ack_once, init_window_ack);
    struct timespec until;
    clock_gettime(CLOCK_MONOTONIC, &until);
    struct timespec minimum = until;
    minimum.tv_nsec += sleep_ms * 1000000L;
    if (minimum.tv_nsec >= 1000000000L) { ++minimum.tv_sec; minimum.tv_nsec -= 1000000000L; }
    until.tv_nsec += 250000000L;
    if (until.tv_nsec >= 1000000000L) { ++until.tv_sec; until.tv_nsec -= 1000000000L; }
    pthread_mutex_lock(&window_lock);
    int wait = void_android_should_park();
    if (wait) {
        if (!sleep_ms) {
            atomic_fetch_add_explicit(&void_android_parks, 1, memory_order_relaxed);
            atomic_store_explicit(&frame_parked, 1, memory_order_relaxed);
        }
        pthread_cond_timedwait(&window_ack_cond, &window_lock, &until);
        if (!sleep_ms) atomic_store_explicit(&frame_parked, 0, memory_order_relaxed);
    }
    pthread_mutex_unlock(&window_lock);
    if (wait && sleep_ms)
        while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &minimum, NULL) == EINTR) {}
    return wait;
}

static int wait_window_ack(uint32_t serial)
{
    pthread_once(&window_ack_once, init_window_ack);
    struct timespec deadline;
    clock_gettime(CLOCK_MONOTONIC, &deadline);
    /* After HOME the game is paused before its surface goes: only frames already under way are still presented, so an
     * answer comes soon or never. EGL holds its own reference to the window. */
    deadline.tv_nsec += void_audio_pause_state() & 1u ? 300000000L : 999999999L;
    if (deadline.tv_nsec >= 1000000000L) { ++deadline.tv_sec; deadline.tv_nsec -= 1000000000L; }
    pthread_mutex_lock(&window_lock);
    while ((int32_t)(window_acked - serial) < 0) {
        int error = pthread_cond_timedwait(&window_ack_cond, &window_lock, &deadline);
        if (error) break;
    }
    int acknowledged = (int32_t)(window_acked - serial) >= 0;
    pthread_mutex_unlock(&window_lock);
    return acknowledged;
}

static void release_input(void)
{
    extern void void_input_cancel(void);
    void_input_cancel();
    void_input_raw_reset();
    pointer_remainder_x = pointer_remainder_y = 0;
    for (unsigned vk = 1; vk < 256; ++vk) if (void_input_key_state(vk) < 0) void_input_key(vk, 0);
    for (int i = 0; i < 8; ++i) void_input_mouse_button(i, 0);
    extern void void_input_gamepad_reset(void);
    void_input_gamepad_reset();
    extern void void_input_drive(float, float, float);
    extern void void_input_horizon_set(float);
    void_input_drive(0, 0, 0);
    void_input_horizon_set(0);
}

JNIEXPORT void JNICALL Java_org_splitsecond_port_GameActivity_nativeSurface(JNIEnv *env, jclass type, jobject surface)
{
    (void)type;
    ANativeWindow *next = surface ? ANativeWindow_fromSurface(env, surface) : NULL;
    /* GameActivity owns the flag-gated Surface frame-rate request. */
    void_log("[gl] nativeSurface next=%p serial=%u at %.1f s", next, window_serial + 1, void_monotonic_ns() / 1e9);
    pthread_mutex_lock(&window_lock);
    ANativeWindow *old = window;
    window = next;
    if (window) {
        ANativeWindow_setBuffersGeometry(window, 0, 0, 0);   /* the renderer may have set a smaller buffer */
        display_width = ANativeWindow_getWidth(window);
        display_height = ANativeWindow_getHeight(window);
        if (!game_started) void_input_set_screen_size(display_width, display_height);
    }
    uint32_t serial = ++window_serial;
    /* ADPF (adpf.c): atomic epoch only, no API or session work under this lock. */
    extern void crashday_adpf_cancel(int blocked);
    crashday_adpf_cancel(!window || (void_audio_pause_state() & 1u));
    pthread_cond_broadcast(&window_cond);
    pthread_mutex_unlock(&window_lock);
    port_fps_rebase();
    if (!surface) release_input();
    if (!surface && old && game_started && !wait_window_ack(serial))
        void_log("[gl] surface detach acknowledgement timed out serial=%u at %.1f s", serial, void_monotonic_ns() / 1e9);
    if (old) ANativeWindow_release(old);
}

void void_android_set_paused(int pause)
{
    uint64_t state = void_audio_pause_state(), next;
    do {
        if ((state & 1u) == (pause ? 1u : 0u)) break;
        next = ((state & ~UINT64_C(1)) + 2u) | (pause ? 1u : 0u);
    } while (!__atomic_compare_exchange_n(&pause_state, &state, next, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE));
    void_android_game_paused();
    pthread_once(&window_ack_once, init_window_ack);
    pthread_mutex_lock(&window_lock);
    pthread_cond_broadcast(&window_ack_cond);
    pthread_mutex_unlock(&window_lock);
    port_fps_rebase();
    extern void crashday_adpf_cancel(int blocked);
    crashday_adpf_cancel(!void_android_render_ready());
    if (pause) release_input();
    else {
        extern void d3d_gl_set_frame_rate(float);
        d3d_gl_set_frame_rate(selected_fps);
    }
    extern void void_audio_lifecycle_changed(void);
    void_audio_lifecycle_changed();
}

/* ---- memory back to the system while the app is in the background ----
 * The game holds about 1 GB. On a tablet with 2.7 GB the system kills it one second after HOME, when the home
 * screen wants memory and everything stalls. So the pages of the paused game go to the compressed swap at once:
 * madvise(MADV_PAGEOUT) from Linux 5.4, /proc/self/reclaim on older Qualcomm kernels. They come back when they
 * are touched. pause-reclaim: 0 never, 1 always, default on devices with less than 4 GB. */
#define RECLAIM_CHUNK (UINT64_C(4) << 20)
#define RECLAIM_THREADS 4
static struct {
    _Atomic int wanted;         /* 0 stops the workers after their current chunk */
    _Atomic int workers;
    _Atomic uint32_t next;
    _Atomic uint64_t bytes;     /* asked for, resident or not */
    uint32_t count, capacity;
    uint64_t (*chunk)[2];
    uint64_t start_ns;
} reclaim;

static uint64_t reclaim_now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec;
}

static int reclaim_enabled(void)
{
    static int on = -1;
    if (on < 0) {
        const char *text = getenv("SS_PAUSE_RECLAIM");
        uint64_t ram = (uint64_t)sysconf(_SC_PHYS_PAGES) * (uint64_t)sysconf(_SC_PAGESIZE);
        on = text && *text ? atoi(text) != 0 : ram < UINT64_C(4) << 30;
    }
    return on;
}

static void *reclaim_worker(void *unused)
{
    (void)unused;
    int file = open("/proc/self/reclaim", O_WRONLY | O_CLOEXEC);
    while (atomic_load(&reclaim.wanted)) {
        uint32_t i = atomic_fetch_add(&reclaim.next, 1);
        if (i >= reclaim.count) break;
        uint64_t at = reclaim.chunk[i][0], size = reclaim.chunk[i][1];
        if (madvise((void *)(uintptr_t)at, (size_t)size, 21 /* MADV_PAGEOUT */)) {
            char text[64];
            int n = snprintf(text, sizeof text, "0x%llx 0x%llx", (unsigned long long)at, (unsigned long long)size);
            if (file < 0 || write(file, text, (size_t)n) != n) break;
        }
        atomic_fetch_add(&reclaim.bytes, size);
    }
    if (file >= 0) close(file);
    if (atomic_fetch_sub(&reclaim.workers, 1) == 1)
        void_log("[memory] background: %llu MB of address space paged out in %llu ms%s",
            (unsigned long long)(atomic_load(&reclaim.bytes) >> 20),
            (unsigned long long)((reclaim_now() - reclaim.start_ns) / 1000000u), atomic_load(&reclaim.wanted) ? "" : ", stopped");
    return NULL;
}

/* UI thread. The private anonymous mappings of at least 256 KB: guest memory and the native heap. */
static void reclaim_background(void)
{
    if (!game_started || !void_android_game_paused() || !reclaim_enabled() || atomic_load(&reclaim.workers)) return;
    reclaim.start_ns = reclaim_now();
    FILE *maps = fopen("/proc/self/maps", "re");
    if (!maps) return;
    char line[512];
    reclaim.count = 0;
    while (fgets(line, sizeof line, maps)) {
        unsigned long long from, to, offset, inode;
        char mode[8], device[16];
        if (sscanf(line, "%llx-%llx %7s %llx %15s %llu", &from, &to, mode, &offset, device, &inode) != 6) continue;
        if (inode || mode[0] != 'r' || mode[3] != 'p' || to - from < 256u * 1024u || strstr(line, "stack")) continue;
        for (uint64_t at = from; at < to; at += RECLAIM_CHUNK) {
            if (reclaim.count == reclaim.capacity) {
                uint32_t capacity = reclaim.capacity ? reclaim.capacity * 2 : 1024;
                void *grown = realloc(reclaim.chunk, capacity * sizeof *reclaim.chunk);
                if (!grown) break;
                reclaim.chunk = grown;
                reclaim.capacity = capacity;
            }
            reclaim.chunk[reclaim.count][0] = at;
            reclaim.chunk[reclaim.count++][1] = to - at < RECLAIM_CHUNK ? to - at : RECLAIM_CHUNK;
        }
    }
    fclose(maps);
    atomic_store(&reclaim.next, 0);
    atomic_store(&reclaim.bytes, 0);
    atomic_store(&reclaim.wanted, 1);
    atomic_store(&reclaim.workers, RECLAIM_THREADS);
    for (int i = 0; i < RECLAIM_THREADS; ++i) {
        pthread_t thread;
        if (pthread_create(&thread, NULL, reclaim_worker, NULL)) atomic_fetch_sub(&reclaim.workers, 1);
        else pthread_detach(thread);
    }
}

/* GameActivity.onPause, after nativePause(true). */
JNIEXPORT void JNICALL Java_org_splitsecond_port_GameActivity_nativeBackground(JNIEnv *env, jclass type)
{
    (void)env;
    (void)type;
    reclaim_background();
}

static atomic_int task_close;
static void *close_removed_task(void *unused)
{
    (void)unused;
    extern unsigned void_files_save_writers(void);
    extern void void_process_exit_now(uint32_t);
    /* Completed saves were synced at close, before the swipe. Give an in-flight
     * transaction a short grace period; an unfinished temporary cannot replace
     * the previous save. Never wait for engine/DLL teardown or a lost surface. */
    struct timespec record_grace = {0, 100000000}; nanosleep(&record_grace, NULL);
    struct timespec delay = {0, 10000000};
    for (unsigned i = 0; i < 100 && void_files_save_writers(); ++i) nanosleep(&delay, NULL);
    void_process_exit_now(0);
    return NULL;
}

JNIEXPORT void JNICALL Java_org_splitsecond_port_GameActivity_nativeClose(JNIEnv *env, jclass type, jboolean immediate)
{
    (void)env; (void)type;
    if (immediate) {
        extern void void_process_exit_now(uint32_t);
        void_process_exit_now(0);
    }
    if (atomic_exchange(&task_close, 1)) return;
    pthread_t thread;
    if (!pthread_create(&thread, NULL, close_removed_task, NULL)) pthread_detach(thread);
    else {
        extern void void_process_exit_now(uint32_t);
        void_process_exit_now(0);
    }
}

JNIEXPORT void JNICALL Java_org_splitsecond_port_GameActivity_nativeCheats(JNIEnv *env, jclass type, jboolean power, jint speed, jboolean rivals, jboolean unlock)
{
    (void)env; (void)type;
    ss_port_cheats_set(power, speed, rivals, unlock);
}

/* Other players are in the session: GameActivity keeps the process and its network alive (SessionService). */
JNIEXPORT jboolean JNICALL Java_org_splitsecond_port_GameActivity_nativeSession(JNIEnv *env, jclass type)
{
    extern int void_net_session_active(void);
    (void)env;
    (void)type;
    return (jboolean)(void_net_session_active() || ss_online_active());
}

/* Cached before any guest threads start. Keep the class, never an Activity. */
static JavaVM *lan_vm;
static jclass lan_class;
static jmethodID lan_update;

static void lan_update_call(void)
{
    JNIEnv *env = NULL;
    int status = (*lan_vm)->GetEnv(lan_vm, (void **)&env, JNI_VERSION_1_6);
    if (status == JNI_EDETACHED) {
        if ((*lan_vm)->AttachCurrentThread(lan_vm, &env, NULL)) return;
    } else if (status != JNI_OK) return;
    (*env)->CallStaticVoidMethod(env, lan_class, lan_update);
    if ((*env)->ExceptionCheck(env)) {
        (*env)->ExceptionClear(env);
        void_log("[network] could not update LAN locks");
    }
    if (status == JNI_EDETACHED) (*lan_vm)->DetachCurrentThread(lan_vm);
}

void void_android_lan_changed(void)
{
    if (!lan_update) return;
    extern int void_machine_is_owned(void);
    /* The Wi-Fi service may answer slowly: other guest threads go on meanwhile. */
    int release = void_machine_is_owned();
    if (release) void_blocking_begin();
    lan_update_call();
    if (release) void_blocking_end();
}

JNIEXPORT jboolean JNICALL Java_org_splitsecond_port_GameActivity_nativeLan(JNIEnv *env, jclass type)
{
    extern int void_net_lan_open(void);
    (void)env;
    (void)type;
    return (jboolean)void_net_lan_open();
}

JNIEXPORT void JNICALL Java_org_splitsecond_port_GameActivity_nativePause(JNIEnv *env, jclass type, jboolean pause)
{
    (void)env;
    (void)type;
    if (!pause) atomic_store(&reclaim.wanted, 0);
    void_android_set_paused(pause);
#ifdef SS_TEST_RECLAIM_ON_PAUSE
    if (pause) reclaim_background();
#endif
    if (pause && __atomic_load_n(&hud_enabled, __ATOMIC_RELAXED)) {
        pthread_mutex_lock(&hud_frames.lock);
        hud_frames.last_ns = 0;
        pthread_mutex_unlock(&hud_frames.lock);
    }
}

int crash_test_requested;

static void *run_game(void *unused)
{
    ss_thread_start("ss-bootstrap", 0);
    (void)unused;
    char selftest_path[1100];
    int selftest = snprintf(selftest_path, sizeof selftest_path, "%s/selftest", data_dir) < (int)sizeof selftest_path &&
        access(selftest_path, F_OK) == 0;
    int result = crashday_game_main(game_dir, data_dir, images_dir, selftest);
    extern void crashday_adpf_thread_close(void);
    crashday_adpf_thread_close();
    atomic_store_explicit(&ss_ui_snapshot, 0, memory_order_release);
    __atomic_store_n(&game_result, result, __ATOMIC_RELEASE);
    void_log("[crashday] Android game thread returned %d", result);
    return NULL;
}

/* Port frame limits: 30 (stock), 40, 45, 50, 60, 75, 90, 120; anything else is the default 60. */
static float port_fps_allowed(float fps)
{
    float r = roundf(fps);
    if (fabsf(fps - r) < .01f && (r == 30.0f || r == 40.0f || r == 45.0f || r == 50.0f || r == 60.0f || r == 75.0f || r == 90.0f || r == 120.0f)) return r;
    return 60.0f;
}

static int configure_fps(float fps)
{
    if (!isfinite(fps) || fps < .001f || fps > 1000.0f) return EINVAL;
    fps = port_fps_allowed(fps);
    if (fps > 60.0f) {
        pthread_mutex_lock(&window_lock);
        int supported = display_max_refresh >= fps - 1.0f;
        pthread_mutex_unlock(&window_lock);
        if (!supported) fps = 60.0f;
    }
    selected_fps = fps;
    port_fps_set_target((int)fps);
    extern void crashday_adpf_set_target(float fps);
    crashday_adpf_set_target(fps); /* the ADPF session's target (adpf.c), also for a later change */
    char value[32];
    snprintf(value, sizeof value, "%.3f", fps);
    if (setenv("CRASHDAY_FPS_LIMIT", value, 1)) return errno;
    if (game_started) {
        extern void d3d_gl_set_frame_rate(float);
        d3d_gl_set_frame_rate(fps);
    }
    return 0;
}

JNIEXPORT jint JNICALL Java_org_splitsecond_port_GameActivity_nativeConfigure(JNIEnv *env, jclass type, jfloat fps)
{
    (void)env;
    (void)type;
    int result = configure_fps(fps);
    if (!result) launcher_fps_configured = 1;
    return result;
}

static int copy_path(JNIEnv *env, jstring text, char *out, size_t cap)
{
    if (!text) return EINVAL;
    const char *value = (*env)->GetStringUTFChars(env, text, NULL);
    if (!value) return ENOMEM;
    int size = snprintf(out, cap, "%s", value);
    (*env)->ReleaseStringUTFChars(env, text, value);
    return size < 0 || size >= (int)cap ? EOVERFLOW : 0;
}

/* <the app's files folder>/<name>, made when missing. The folder next to java.io.tmpdir, which
 * Android sets to the app's cache folder; the system empties that one when storage runs low. */
static int private_folder(JNIEnv *env, const char *name, char *out, size_t cap)
{
    jclass system = (*env)->FindClass(env, "java/lang/System");
    jmethodID get = system ? (*env)->GetStaticMethodID(env, system, "getProperty", "(Ljava/lang/String;)Ljava/lang/String;") : NULL;
    jstring key = get ? (*env)->NewStringUTF(env, "java.io.tmpdir") : NULL;
    jstring value = key ? (jstring)(*env)->CallStaticObjectMethod(env, system, get, key) : NULL;
    char path[1024] = "";
    if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
    else if (value && copy_path(env, value, path, sizeof path)) path[0] = 0;
    char *last = strrchr(path, '/');
    if (!last || strcmp(last, "/cache")) return 0;
    *last = 0;
    int count = snprintf(out, cap, "%s/files", path);
    if (count <= 0 || (size_t)count >= cap || (mkdir(out, 0700) && errno != EEXIST)) return 0;
    count = snprintf(out, cap, "%s/files/%s", path, name);
    return count > 0 && (size_t)count < cap && (mkdir(out, 0700) == 0 || errno == EEXIST);
}

JNIEXPORT jint JNICALL Java_org_splitsecond_port_GameActivity_nativeStart(JNIEnv *env, jclass type,
    jstring game, jstring images, jstring data, jobject assets, jboolean crash_test, jint render_scale)
{
    if (render_scale < 25 || render_scale > 200) return EINVAL;
    extern void void_android_asset_init(JNIEnv *, jobject);
    void_android_asset_init(env, assets);
    if (game_started) return 0;
    if (!lan_class && !(*env)->GetJavaVM(env, &lan_vm)) {
        lan_class = (*env)->NewGlobalRef(env, type);
        if (lan_class) lan_update = (*env)->GetStaticMethodID(env, type, "updateLanLocks", "()V");
        if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
    }
    int error = copy_path(env, game, game_dir, sizeof game_dir);
    if (error) return error;
    error = copy_path(env, images, images_dir, sizeof images_dir);
    if (error) return error;
    error = copy_path(env, data, data_dir, sizeof data_dir);
    if (error) return error;
    {
        /* GLES program binaries (d3d9_shader.c) need a cache folder; without one every start
         * compiled and linked each material's program again in the frame that first drew it.
         * It is in the app's private storage: a new file in the shared storage of userdata took
         * 60 to 130 ms in the middle of a race (FUSE and the media database, Redmi Note 8 Pro). */
        char cache[1100], old[1100];
        int count = snprintf(old, sizeof old, "%s/ShaderCache", data_dir);
        if (count <= 0 || count >= (int)sizeof old) old[0] = 0;
        if (private_folder(env, "ShaderCache", cache, sizeof cache)) void_files_set_cache(cache, old);
        else if (old[0] && (mkdir(old, 0775) == 0 || errno == EEXIST)) void_files_set_cache(old, "");
    }
    char verbose_path[1100];
    if (snprintf(verbose_path, sizeof verbose_path, "%s/verbose", data_dir) < (int)sizeof verbose_path)
        void_verbose = access(verbose_path, F_OK) == 0;
    if (void_verbose) setenv("VOID_TRACE_CALLS", "00405BA0,005CF620,006B7DA0,006B8FF0,006B87B0,00666D80", 1);
    char menu_debug_path[1100];
    if (snprintf(menu_debug_path, sizeof menu_debug_path, "%s/menu-debug", data_dir) < (int)sizeof menu_debug_path)
        menu_debug = access(menu_debug_path, F_OK) == 0;
    /* Diagnostics: <data>/count-thunks logs the busiest imports with the frame statistics. */
    char thunks_path[1100];
    if (snprintf(thunks_path, sizeof thunks_path, "%s/count-thunks", data_dir) < (int)sizeof thunks_path &&
        access(thunks_path, F_OK) == 0)
        setenv("VOID_COUNT_THUNKS", "1", 1);
    /* <data>/dump-frames and <data>/trace-frame hold one decimal (VOID_DUMP_FRAMES /
     * VOID_TRACE_FRAME). Absent files leave the stock path alone. */
    /* Native DSP plus MPEG. The game retains its six-channel mixer. Reverb's native adapter admits
     * only its verified small domain and otherwise runs the lifted function.
     * Environment and
     * per-title files below retain explicit overrides, including zero. */
    setenv("SS_FMOD_NATIVE_DSP", "1", 0);
    setenv("SS_FMOD_NATIVE_DSP_DISABLE", "", 0);
    static const char *const diag_env[][2] = {
        { "shadow-softness", "SS_BOA_SHADOW_SOFTNESS" },
        { "shadow-distance", "SS_BOA_SHADOW_DISTANCE" },
        { "opponent-cars", "SS_BOA_OPPONENT_CARS" },

        { "aa", "SS_BOA_AA" },
        { "sharpen", "SS_BOA_SHARPEN" },

        { "gles-deband", "SS_BOA_DEBAND" },
        { "anisotropy", "SS_BOA_ANISOTROPY" },

        { "motion-blur", "SS_BOA_MOTION_BLUR" },
        { "vignette", "SS_BOA_VIGNETTE" },
        { "screen-gradient", "SS_BOA_SCREEN_GRADIENT" },
        { "lens-flare", "SS_BOA_LENS_FLARE" },
        { "explosion-shake", "SS_BOA_EXPLOSION_SHAKE" },

        { "input-debug", "SS_INPUT_DEBUG" },
        { "ui-debug", "PORT_UI_DEBUG" },
        { "net-trace", "SS_NET_TRACE" },            /* network.c: 1 = log the datagrams by kind */
        { "frame-times", "SS_FRAME_LOG" },
        { "fps-gate", "SS_FPS_GATE" },
        { "slow-motion-60", "SS_SLOW_MOTION_60" },
        { "frame-csv", "SS_FRAME_CSV" },
        { "machine-direct", "SS_MACHINE_DIRECT" },
        { "machine-priority", "SS_MACHINE_PRIORITY" },
        { "machine-profile", "SS_MACHINE_PROFILE" },
        { "machine-trace", "SS_MACHINE_TRACE" },
        { "machine-gaps", "SS_MACHINE_GAPS" },
        { "wait-ready-inline", "SS_WAIT_READY_INLINE" },
        { "pace-slack", "SS_PACE_SLACK" },
        { "fps-limit", "PORT_FPS_LIMIT" },
        { "host-ticks", "SS_HOST_TICKS" },
        { "host-ai", "SS_HOST_AI_GATE" },
        { "fps-steps", "SS_FPS_STEPS" },
        { "affinity", "SS_AFFINITY" },
        { "main-nice", "SS_MAIN_NICE" },
        { "jobwait-native", "SS_JOBWAIT_NATIVE" },
        { "native-lib", "SS_NATIVE_LIB" },
        { "native-lib-verify", "SS_NATIVE_LIB_VERIFY" },
        { "native-kernels", "SS_NATIVE_KERNELS" },
        { "havok-native", "SS_HAVOK_NATIVE" },
        { "sleep-trace", "SS_SLEEP_TRACE" },
        { "hangwatch", "SS_HANGWATCH" },           /* ss_hangwatch.c: 0 = no report and no wake-up when the picture stops */
        { "hang-test", "SS_HANG_TEST" },           /* the game thread loses a wake-up at this frame */
        { "rtsync-trace", "SS_RTSYNC_TRACE" },
        { "livery-trace", "SS_LIVERY_TRACE" },
        { "livery-mt", "SS_LIVERY_MT" },
        { "livery-cache", "SS_LIVERY_CACHE" },
        { "lock-shadow", "SS_LOCK_SHADOW" },
        { "palette-ring", "SS_PALETTE_RING" },
        { "rtsync-async", "SS_RTSYNC_ASYNC" },
        { "sleep-skip", "SS_SLEEP_SKIP" },
        { "worker-nice", "SS_WORKER_NICE" },
        { "parallel-guest", "SS_PARALLEL_GUEST" },
        { "host-lean", "SS_HOST_LEAN" },
        { "job-wait-ms", "SS_JOB_WAIT_MS" },       /* idle wait of the job workers: 5 = as the game, absent = 200 */
        { "prime-starts", "SS_PRIME_STARTS" },
        { "power-cheat", "SS_POWER_CHEAT" },
        { "machine-signal-unlocked", "SS_MACHINE_SIGNAL_UNLOCKED" },
        { "reverb-capture", "SS_REVERB_CAPTURE" },
        { "wait-direct", "SS_WAIT_DIRECT" },
        { "fmod-native-dsp", "SS_FMOD_NATIVE_DSP" },
        { "fmod-dsp-stats", "SS_FMOD_DSP_STATS" },
        { "audio-channel-test", "SS_AUDIO_CHANNEL_TEST" },
        { "fmod-block", "SS_FMOD_BLOCK" },
        { "fmod-no-reverb", "SS_FMOD_NO_REVERB" },
        { "fmod-max-channels", "SS_FMOD_MAX_CHANNELS" },
        { "shader-wait", "VOID_SHADER_WAIT" },
        { "dump-frames", "VOID_DUMP_FRAMES" },
        { "gl-census", "SS_GL_CENSUS" },           /* d3d9_glcensus.inc: 1 = log GL calls per frame by type */
        { "gl-lean", "SS_GL_LEAN" },               /* d3d9_gllean.inc: 0 = send repeated GL state again, default 1 */
        { "gl-chain", "SS_GL_CHAIN" },             /* d3d9_glchain.inc: 0 = 16 draws for the exposure blur, default 1 = one dispatch */
        { "gl-arena", "SS_GL_ARENA" },             /* d3d9_glarena.inc: 0 = a GL buffer for every static vertex and index buffer, default 1 */
        { "gl-stream", "SS_GL_STREAM" },           /* d3d9_resource.c: 0 = map a vertex buffer for every small append, default 1 */
        { "trace-frame", "VOID_TRACE_FRAME" },
        { "vk-texture-workarounds", "VOID_VK_TEXTURE_WORKAROUNDS" },
        { "gles-astc", "SS_GLES_ASTC" },           /* d3d9_gl.c: 0 = DXT textures decoded to RGBA8 on GPUs without S3TC, as before; default ASTC */
        { "gles-version", "CRASHDAY_GLES_VERSION" },
        { "pause-reclaim", "SS_PAUSE_RECLAIM" },   /* 1: give memory back in the background, 0: never */
        { "scene-lines", "SS_SCENE_LINES" },       /* ss_scene.c: lines of the 3D picture, 0 = automatic; wins over the option */
        { "screen-lines", "SS_SCREEN_LINES" },     /* display.c: lines that count as the screen's */
        { "gpu-fast", "SS_GPU_FAST" },             /* ss_scene.c: 1 or 0 instead of what the GPU's name says */
        { "gles-controls", "SS_GLES_CONTROLS" },   /* 0: the system composes the touch controls */
        { "gles-window", "SS_GLES_WINDOW" },       /* 0: full-size window buffer, 1: size of the game's picture */
        { "gles-pass-opt", "SS_GLES_PASS_OPT" },   /* d3d9_gl.c: 0 = passes reload old content, default 7 */
        { "gles-post", "SS_GLES_POST" },           /* d3d9_glpost.inc: 0 = every pass as the game draws it, 5 = composite and HUD joined, 7 = tone mapping too */
        { "gles-light", "SS_GLES_LIGHT" },         /* d3d9_gllight.inc: 1 = one depth copy serves the whole frame, 0 = the game's two */
        { "gles-light-early", "SS_GLES_LIGHT_EARLY" }, /* d3d9_gllight.inc: 1 = the lighting writes no depth, 0 = as the game */
        { "gles-blur", "SS_GLES_BLUR" },           /* d3d9_glblur.inc: 1 = the motion blur finds its matrix by number, 0 = as the game */
        { "gles-light-list", "SS_GLES_LIGHT_LIST" }, /* d3d9_gllight.inc: 1 = the gles-light options work for every lighting shader, 0 = for two */
        { "gles-light-sun", "SS_GLES_LIGHT_SUN" }, /* d3d9_gllight.inc: 1 = no shadow look-ups where the sun gives no light, 0 = as the game */
        { "gles-light-swap", "SS_GLES_LIGHT_SWAP" }, /* d3d9_glswap.inc: 1 = the lighting pass changes to another depth buffer, 0 = it copies the depth first */
        { "gles-black-lamps", "SS_GLES_BLACK_LAMPS" }, /* d3d9_gllamps.inc: 1 = lamps with the colour 0 0 0 are not drawn, 0 = as the game */
        { "gles-shadow", "SS_GLES_SHADOW" },       /* d3d9_glshadow.inc: 1 = the old shadow map is not loaded, 2 = and cleared at once, 0 = as the game */
        { "gles-fade", "SS_GLES_FADE" },           /* d3d9_glfade.inc: 1 = no fade discard where it can not cut, 0 = the game's shaders */
        { "gles-scene", "SS_GLES_SCENE" },         /* d3d9_gllight.inc: 1 = the scene in R11F_G11F_B10F, 0 = RGBA16F */
        { "gles-fbo-keep", "SS_GLES_FBO_KEEP" },   /* d3d9_gl.c: one framebuffer object per set of attachments, default on PowerVR */
        { "gles-fbo-ring", "SS_GLES_FBO_RING" },   /* d3d9_gl.c: framebuffer objects the passes take turns in, 1 = one, default 2 on Mali */
        { "gles-pass-depth", "SS_GLES_PASS_DEPTH" }, /* d3d9_gl.c: 1 = a pass without a depth surface does not keep the last one, 0 = it does */
        { "gles-stencil-clear", "CRASHDAY_GLES_STENCIL_CLEAR" },
        { "gles-ff-alpha", "CRASHDAY_GLES_FF_ALPHA" },
        { "gles-msrtt", "CRASHDAY_GLES_MSRTT" },
        { "gles-cards", "SS_GLES_CARDS" },         /* d3d9_glcards.inc: 1 = textures of the menu cards are drawn only when their picture changes, 0 = in every frame */
        { "gles-invalidate", "CRASHDAY_GLES_INVALIDATE" },
        { "gles-fuse-promo", "CRASHDAY_GLES_FUSE_PROMO" },
        { "vk-clear-on-load", "CRASHDAY_VK_CLEAR_ON_LOAD" },
        { "d3dx-math", "CRASHDAY_D3DX_MATH" },
        { "d3dx-textures", "CRASHDAY_D3DX_TEXTURES" },
        { "audio-cpus", "CRASHDAY_AUDIO_CPUS" },
        { "ui-depth", "CRASHDAY_UI_DEPTH" },
        { "vk-prewarm", "CRASHDAY_VK_PREWARM" },
        { "vk-slots", "CRASHDAY_VK_SLOTS" },
        { "vk-ff-spec", "CRASHDAY_VK_FF_SPEC" },
        { "vk-up-fast", "CRASHDAY_VK_UP_FAST" },
        { "vk-eager-read", "CRASHDAY_VK_EAGER_READ" },
        { "vk-slowlog", "CRASHDAY_VK_SLOWLOG" },
        { "vk-attribution", "CRASHDAY_VK_ATTRIBUTION" },
        { "vk-whiteout-trace", "CRASHDAY_VK_WHITEOUT_TRACE" },
        { "vk-sync-validation", "CRASHDAY_VK_SYNC_VALIDATION" },
        { "vk-pred-discard", "CRASHDAY_VK_PRED_DISCARD" },
        { "vk-promo-1x", "CRASHDAY_VK_PROMO_1X" },
        { "vk-promo-depth-clear", "CRASHDAY_VK_PROMO_DCLEAR" },
        { "vk-blit-redirect", "CRASHDAY_VK_BLIT_REDIRECT" },
        { "vk-scene-dontcare", "CRASHDAY_VK_SCENE_DONTCARE" },
        { "vk-bb-dontcare", "CRASHDAY_VK_BB_DONTCARE" },
        { "vk-blit-copy", "CRASHDAY_VK_BLIT_COPY" },
        { "vk-ps-mediump", "CRASHDAY_VK_PS_MEDIUMP" },
        { "adpf-wide", "SS_ADPF_WIDE" },
        { "adpf-target", "SS_ADPF_TARGET_PCT" },
        { "handoff-spin", "SS_HANDOFF_SPIN" },
        { "rt-off-guest", "SS_RT_OFF_GUEST" },
        { "guest-exclusive", "SS_GUEST_EXCLUSIVE" },
        { "guest-one-core", "SS_GUEST_ONE_CORE" }, /* absent or "auto": threads.c decides by CPU class */
    };
    for (unsigned di = 0; di < sizeof diag_env / sizeof diag_env[0]; ++di) {
        char diag_path[1100], value[32];
        if (snprintf(diag_path, sizeof diag_path, "%s/%s", data_dir, diag_env[di][0]) >= (int)sizeof diag_path)
            continue;
        int fd = open(diag_path, O_RDONLY);
        if (fd < 0) continue;
        int n = (int)read(fd, value, sizeof value - 1);
        close(fd);
        if (n <= 0) continue;
        value[n] = 0;
        if (!strcmp(diag_env[di][0], "main-nice") || !strcmp(diag_env[di][0], "worker-nice")) {
            /* Signed values and strict range/trailing-text validation in core.c. */
            if (n < (int)sizeof value - 1) setenv(diag_env[di][1], value, 1);
            continue;
        }
        char *end = value;
        while (*end >= '0' && *end <= '9') ++end;
        if (end == value || (*end && *end != '\n' && *end != '\r')) continue;
        *end = 0;
        setenv(diag_env[di][1], value, 1);
        void_log("[gl] %s=%s from %s", diag_env[di][1], value, diag_env[di][0]);
    }
    extern void ss_native_lib_init(void);
    ss_native_lib_init();
    ss_affinity_configure();
    {
        const char *fps = getenv("PORT_FPS_LIMIT");
        if (!launcher_fps_configured)
            configure_fps(fps ? port_fps_allowed(strtof(fps, NULL)) : selected_fps);
    }
    {
        const char *host = getenv("SS_HOST_TICKS");
        /* gen 34: the host 60 Hz tick scheduler is the default at every frame limit; at 30 it spreads the
         * stock catch-up (2 or 4 ticks per frame) into 1..4 ticks: Mali-G615 tablet race 25.0-25.5 -> 28.3-28.7 fps,
         * frame p95 62-65 -> 49-50 ms. userdata host-ticks=0 restores the stock 30 Hz tick pairs. */
        port_fps_set_host_ticks(!(host && !strcmp(host, "0")));
        const char *power = getenv("SS_POWER_CHEAT");              /* userdata/power-cheat, else the player's option */
        if (!power) power = getenv("PORT_OPTION_POWER_CHEAT");
        const char *speed = getenv("PORT_OPTION_GAME_SPEED");
        const char *rivals = getenv("PORT_OPTION_AI_FULL_POWER_BAR");
        const char *unlock = getenv("PORT_OPTION_UNLOCK_ALL_CONTENT");
        ss_port_cheats_set(power && !strcmp(power, "1"), speed ? atoi(speed) : 100, rivals && !strcmp(rivals, "1"), unlock && !strcmp(unlock, "1"));
        void_log("[fps] mode=%d%s", port_fps_target(), port_fps_target() > 30 ? "" :
                 port_fps_scheduler_active() ? "-host" : "-stock");
    }
    /* Output mode changes only on a full application start. */
    {
        const char *option = getenv("PORT_OPTION_AUDIO_OUTPUT");
        char path[1100], value[32];
        snprintf(value, sizeof value, "%s", option ? option : "stereo");
        snprintf(path, sizeof path, "%s/audio-output", data_dir);
        FILE *f = fopen(path, "r");
        if (f) {
            if (fgets(value, sizeof value, f)) value[strcspn(value, "\r\n")] = 0;
            fclose(f);
        }
        if (strcmp(value, "stereo") && strcmp(value, "surround") && strcmp(value, "legacy"))
            snprintf(value, sizeof value, "stereo");
        setenv("SS_AUDIO_OUTPUT", value, 1);
        setenv("SS_FMOD_STEREO", !strcmp(value, "legacy") ? "1" : "0", 1);
        void_log("[ss-audio] output=%s restart-required=1", value);
        if (!strcmp(value, "legacy"))
            void_log("[ss-audio] legacy VoiceDSP width risk: 008A5610 -> 008A86E0 writes six positions; mixer width=2; not observed out-of-bounds");
    }
    /* Audio profile is a word rather than a decimal diagnostic. */
    {
        char path[1100], value[32];
        snprintf(path, sizeof path, "%s/audio-profile", data_dir);
        FILE *f = fopen(path, "r");
        if (f) {
            if (fgets(value, sizeof value, f)) {
                value[strcspn(value, "\r\n")] = 0;
                if (!strcmp(value, "auto") || !strcmp(value, "full") || !strcmp(value, "light"))
                    setenv("SS_AUDIO_PROFILE", value, 1);
            }
            fclose(f);
        }
    }
    /* guest-cores is a word (prime, cpu4-7, cpu4-6), not a decimal diagnostic. */
    {
        char path[1100], value[32];
        if (snprintf(path, sizeof path, "%s/guest-cores", data_dir) < (int)sizeof path) {
            int fd = open(path, O_RDONLY);
            if (fd >= 0) {
                int n = (int)read(fd, value, sizeof value - 1);
                close(fd);
                if (n > 0) {
                    value[n] = 0;
                    size_t len = strcspn(value, "\r\n");
                    value[len] = 0;
                    if (!strcmp(value, "prime") || (len > 4 && !strncmp(value, "cpu", 3) && strchr(value, '-'))) {
                        setenv("SS_GUEST_CORES", value, 1);
                        void_log("[gl] SS_GUEST_CORES=%s", value);
                    }
                }
            }
        }
    }
    /* <data_dir>/skip-intro is 0 or 1 only (userdata or userdata-<test>, not filesDir).
     * Valid file overrides the launcher env. Absent or malformed keeps it.
     * Unset or non 0/1 falls back to default ON. */
    {
        const char *source = "launcher";
        char path[1100], raw[32];
        int from_file = 0;
        if (snprintf(path, sizeof path, "%s/skip-intro", data_dir) < (int)sizeof path) {
            int fd = open(path, O_RDONLY);
            if (fd >= 0) {
                int n = (int)read(fd, raw, sizeof raw - 1);
                close(fd);
                if (n > 0) {
                    raw[n] = 0;
                    if ((raw[0] == '0' || raw[0] == '1') && (raw[1] == 0 || raw[1] == '\n' || raw[1] == '\r')) {
                        raw[1] = 0;
                        setenv("PORT_SKIP_INTRO", raw, 1);
                        source = "skip-intro";
                        from_file = 1;
                    } else {
                        void_log("[gl] skip-intro rejected (want 0 or 1)");
                    }
                }
            }
        }
        if (!from_file) {
            const char *cur = getenv("PORT_SKIP_INTRO");
            if (!cur || (strcmp(cur, "0") != 0 && strcmp(cur, "1") != 0)) {
                setenv("PORT_SKIP_INTRO", "1", 1);
                source = "default";
            }
        }
        {
            const char *eff = getenv("PORT_SKIP_INTRO");
            void_log("[gl] PORT_SKIP_INTRO=%s mode=%s source=%s",
                eff ? eff : "", (eff && strcmp(eff, "1") == 0) ? "input" : "off", source);
        }
    }
    /* Hexadecimal per-function exclusions are deliberately separate from the
     * decimal diagnostic switches. Read before the FMOD producer starts. */
    {
        char path[1100], value[256];
        snprintf(path, sizeof path, "%s/fmod-native-dsp-disable", data_dir);
        int fd = open(path, O_RDONLY);
        if (fd >= 0) {
            int n = (int)read(fd, value, sizeof value - 1);
            close(fd);
            if (n > 0) {
                value[n] = 0;
                size_t len = strcspn(value, "\r\n");
                value[len] = 0;
                if (len && strspn(value, "0123456789abcdefABCDEF,") == len) {
                    setenv("SS_FMOD_NATIVE_DSP_DISABLE", value, 1);
                    void_log("[ss-fmod-dsp] disable=%s", value);
                }
            }
        }
    }
    void_log("[ss-audio] defaults native-dsp=%s output=%s disable=%s",
        getenv("SS_FMOD_NATIVE_DSP"), getenv("SS_AUDIO_OUTPUT"),
        getenv("SS_FMOD_NATIVE_DSP_DISABLE"));
    const char *renderer = getenv("PORT_RENDERER");
    if (!renderer || !*renderer) renderer = getenv("PORT_OPTION_RENDERER");
    if (setenv("CRASHDAY_RENDERER", renderer && *renderer ? renderer : "gles", 1)) return errno;
    /* What really runs: a renderer an earlier version stored and this one does not offer is replaced there. */
    char running[32];
    snprintf(running, sizeof running, "%s", cdr_renderer_id());
    if (setenv("CRASHDAY_RENDERER", running, 1) || setenv("PORT_RENDERER", running, 1)) return errno;
    void_input_configure_debug();
    char scale[16];
    snprintf(scale, sizeof scale, "%d", render_scale);
    if (setenv("CRASHDAY_RENDER_SCALE", scale, 1)) return errno;
    extern int crash_test_requested;
    crash_test_requested = crash_test;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 64u << 20);
    pthread_t thread;
    atomic_store_explicit(&ss_ui_snapshot, 0, memory_order_release);
    error = pthread_create(&thread, &attr, run_game, NULL);
    pthread_attr_destroy(&attr);
    if (error) return error;
    pthread_detach(thread);
    game_started = 1;
    return 0;
}

JNIEXPORT jint JNICALL Java_org_splitsecond_port_GameActivity_nativeStatus(JNIEnv *env, jclass type)
{
    (void)env;
    (void)type;
    int result = __atomic_load_n(&game_result, __ATOMIC_ACQUIRE);
    if (result != INT_MIN) return result;
    if (__atomic_load_n(&frame_ready, __ATOMIC_ACQUIRE)) return INT_MAX;
    return __atomic_load_n(&launcher_ready, __ATOMIC_ACQUIRE) ? INT_MAX - 1 : INT_MIN;
}

JNIEXPORT jboolean JNICALL Java_org_splitsecond_port_GameActivity_nativeLauncherClick(JNIEnv *env, jclass type)
{
    (void)env;
    (void)type;
    extern int void_window_launcher_click(void);
    return void_window_launcher_click() ? JNI_TRUE : JNI_FALSE;
}

static uint32_t crashday_ui_container(void)
{
    if (!void_vm_readable(0x869418u, 4)) return 0;
    uint32_t ui = MEM32(0x869418u);
    uint32_t widgets = ui && void_vm_readable(ui, 0x2A8) ? MEM32(ui + 0x264) : 0;
    if (!widgets || !void_vm_readable(widgets + 0x30, 12)) return 0;
    uint32_t count = (uint16_t)MEM16(widgets + 0x30);
    if (!count || count > 64 || !void_vm_readable(MEM32(widgets + 0x34), count * 4)) return 0;
    return widgets;
}

static const char *crashday_widget_text(uint32_t widget)
{
    if (!void_vm_readable(widget, 0x38)) return NULL;
    uint32_t length = MEM32(widget + 0x30);
    if (length > 127) return NULL;
    uint32_t address = length < 16 ? widget + 0x20 : MEM32(widget + 0x20);
    if (!address || !void_vm_readable(address, length + 1) || MEM8(address + length)) return NULL;
    return (const char *)GPTR(address);
}

static int crashday_widget_name(uint32_t widget, const char *expected)
{
    const char *name = crashday_widget_text(widget);
    return name && !strcmp(name, expected);
}

static int crashday_widget_caption(uint32_t widget, const char *expected)
{
    if (!void_vm_readable(widget, 0x1A0)) return 0;
    uint32_t length = MEM32(widget + 0x190);
    if (length > 128) return 0;
    uint32_t address = length < 16 ? widget + 0x180 : MEM32(widget + 0x180);
    if (!address || !void_vm_readable(address, length + 1)) return 0;
    char *caption = void_astr_utf8(address);
    int match = caption && !strcmp(caption, expected);
    free(caption);
    return match;
}

static uint32_t crashday_race_player(void)
{
    uint32_t race = MEM32(0x87C79Cu);
    uint32_t players = race && void_vm_readable(race + 0x64, 4) ? MEM32(race + 0x64) : 0;
    uint32_t player = players && void_vm_readable(players + 4, 4) ? MEM32(players + 4) : 0;
    return player && void_vm_readable(player + 0x654, 20) ? player : 0;
}

static struct {
    uint32_t player, state, count;
    int drawing;
    float bounds[8][4];
} race_menu;

void crashday_race_menu_begin(uint32_t player)
{
    race_menu.player = player;
    race_menu.state = player && void_vm_readable(player + 0x654, 1) ? MEM8(player + 0x654) : 0;
    race_menu.count = 0;
    race_menu.drawing = race_menu.state != 0;
}

void crashday_race_menu_end(void) { race_menu.drawing = 0; }

void crashday_race_menu_button(void)
{
    if (!race_menu.drawing || race_menu.count >= 8 || !void_vm_readable(g_esp + 4, 8)) return;
    float x = g_xmm[2].f32[0], y = g_xmm[3].f32[0], w = MEMF(g_esp + 4), h = MEMF(g_esp + 8);
    if (!isfinite(x) || !isfinite(y) || !isfinite(w) || !isfinite(h) || w <= 0 || h <= 0) return;
    float *b = race_menu.bounds[race_menu.count++];
    b[0] = x - w / 2; b[1] = y - h / 2; b[2] = w; b[3] = h;
}

static int crashday_race_menu_select(float x, float y)
{
    if (!isfinite(x) || !isfinite(y) || x < 0 || x > 1 || y < 0 || y > 1) return 0;
    uint32_t player = crashday_race_player(), renderer = MEM32(0x870260u);
    if (!player || player != race_menu.player || !race_menu.state || MEM8(player + 0x654) != race_menu.state ||
        !renderer || !void_vm_readable(renderer + 0xE4, 4)) return 0;
    x *= 640 * MEMF(renderer + 0xE4); y *= 480;
    int hit = -1;
    float nearest = 129;
    for (unsigned i = 0; i < race_menu.count; ++i) {
        const float *b = race_menu.bounds[i];
        float dx = fmaxf(0, fmaxf(b[0] - x, x - b[0] - b[2]));
        float dy = fmaxf(0, fmaxf(b[1] - y, y - b[1] - b[3]));
        float distance = dx * dx + dy * dy;
        if (dx <= 8 && dy <= 8 && distance < nearest) {
            hit = (int)i; nearest = distance;
        }
    }
    if (hit < 0 && race_menu.state == 3) hit = 0; /* A blank-area tap continues the original finish menu. */
    if (hit < 0 || !void_vm_writable(player + 0x658, 4)) return 0;
    /* HUD menus have no mouse handler: select the nearest drawn row, then use ordinary Enter. */
    MEM32(player + 0x658) = (uint32_t)hit;
    return 1;
}

JNIEXPORT jboolean JNICALL Java_org_splitsecond_port_GameActivity_nativeRaceMenuSelect(JNIEnv *env, jclass type, jfloat x, jfloat y)
{
    (void)env; (void)type;
    if (!game_started) return JNI_FALSE;
    void_machine_enter();
    int hit = crashday_race_menu_select(x, y);
    void_machine_leave();
    return hit ? JNI_TRUE : JNI_FALSE;
}

static uint32_t crashday_race_car(void)
{
    /* The race HUD uses 0040A630's player collection; 87CBB4 is CDUser. */
    uint32_t players = MEM32(0x868DB8u);
    uint32_t first = players && void_vm_readable(players, 8) ? MEM32(players) : 0;
    uint32_t end = players && void_vm_readable(players, 8) ? MEM32(players + 4) : 0;
    uint32_t player = first && end > first && void_vm_readable(first, 4) ? MEM32(first) : 0;
    return player && void_vm_readable(player + 0xCAB0, 4) ? MEM32(player + 0xCAB0) : 0;
}

uint32_t crashday_steering_bits(uint32_t car, uint32_t previous)
{
    if (!__atomic_load_n(&instant_steering, __ATOMIC_ACQUIRE) ||
        !__atomic_load_n(&digital_steering, __ATOMIC_ACQUIRE) || car != crashday_race_car() ||
        !void_vm_writable(car + 0x6CB0, 4) || !void_vm_writable(car + 0x6E18, 4) ||
        !void_vm_readable(car + 0x7177, 2) || !void_vm_readable(car + 0x6858, 4)) return previous;
    float angle = MEMF(car + 0x6858);
    if (!isfinite(angle) || angle < 0 || angle > 180) return previous;
    float target = angle * ((MEM8(car + 0x7178) != 0) - (MEM8(car + 0x7177) != 0));
    MEMF(car + 0x6CB0) = MEMF(car + 0x6E18) = target;
    return MEM32(car + 0x6CB0);
}

static int crashday_race_weapons(void)
{
    uint32_t car = crashday_race_car();
    if (!car || !void_vm_readable(car + 0x6ACC, 1) || !void_vm_readable(car + 0x7154, 4)) return 0;
    /* Original HUD 005B09B5/005B0C63 tests the secondary weapon and minigun independently. */
    return (MEM8(car + 0x6ACC) ? 0x0100 : 0) | (MEM32(car + 0x7154) ? 0x0200 : 0);
}

static int crashday_racing_scene(void)
{
    uint32_t session = MEM32(0x8692E8u);
    if (session && void_vm_readable(session + 0xB0, 1) && MEM8(session + 0xB0) == 4) return 18;
    /* Original 0047A9D0: first local player's vehicle health determines wrecked state. */
    uint32_t car = crashday_race_car();
    if (car && void_vm_readable(car + 0x7198, 4) && MEMF(car + 0x7198) <= 0) return 17;
    return 9;
}

static int crashday_hud_hit(float x, float y)
{
    uint32_t renderer = MEM32(0x870260u);
    if (!isfinite(x) || !isfinite(y) || x < 0 || x > 1 || y < 0 || y > 1 ||
        !renderer || !void_vm_readable(renderer + 0xE4, 4) || !crashday_race_car() || crashday_racing_scene() != 9) return 0;
    float right = 640 * MEMF(renderer + 0xE4), px = x * right, py = y * 480;
    if (px >= right - 175 && px <= right - 15 && py >= crashday_hud_y(329, 250) && py <= crashday_hud_y(470, 250)) return 1;
    uint32_t hud = crashday_race_player();
    uint32_t settings = hud && void_vm_readable(hud + 0x14, 4) ? MEM32(hud + 0x14) : 0;
    if (settings && void_vm_readable(settings + 5, 1) && MEM8(settings + 5) &&
        px >= 13 && px <= 163 && py >= crashday_hud_y(323, 230) && py <= crashday_hud_y(463, 230)) return 2;
    return 0;
}

JNIEXPORT jint JNICALL Java_org_splitsecond_port_GameActivity_nativeHudHit(JNIEnv *env, jclass type, jfloat x, jfloat y)
{
    (void)env; (void)type;
    if (!game_started) return 0;
    void_machine_enter();
    int hit = crashday_hud_hit(x, y);
    void_machine_leave();
    return hit;
}

static uint32_t crashday_editor_view(void)
{
    uint32_t editor = MEM32(0x86942Cu), widgets = crashday_ui_container();
    if (!editor || !widgets || MEM8(0x869C1Au) || !void_vm_readable(editor + 0x14, 4)) return 0;
    unsigned count = (uint16_t)MEM16(widgets + 0x30);
    for (unsigned i = 0; i < count; ++i) {
        uint32_t w = MEM32(MEM32(widgets + 0x34) + i * 4);
        if (crashday_widget_name(w, "picClickArea") && void_vm_readable(w, 0x88) && MEM8(w + 0x75)) {
            uint32_t view = MEM32(editor + 0x14);
            return view && void_vm_readable(view, 0x5C) ? view : 0;
        }
    }
    return 0;
}

static uint32_t crashday_replay_hud(void)
{
    uint32_t session = MEM32(0x8692E8u), race = MEM32(0x87C79Cu);
    if (!session || !void_vm_readable(session + 0x1C, 1) || !MEM8(session + 0x1C) ||
        !race || !void_vm_readable(race + 0x64, 4) || MEM8(race + 0x55)) return 0;
    uint32_t players = MEM32(race + 0x64);
    if (!players || !void_vm_readable(players, 8)) return 0;
    uint32_t owner = MEM32(players + 4);
    if (!owner || !void_vm_readable(owner + 0xC, 4)) return 0;
    uint32_t hud = MEM32(owner + 0xC);
    /* The controller type changes with the camera; the replay HUD retains its own class. */
    return hud && void_vm_readable(hud, 0x2D4) && MEM32(hud) == 0x007F43F0u && MEM8(hud + 0x298) < 9 ? hud : 0;
}

static int crashday_replay_state(void)
{
    uint32_t hud = crashday_replay_hud();
    if (!hud) return 0;
    /* The mouse menu times out after one second; touch selection waits for confirmation. */
    if (MEM8(hud + 0x299) && void_vm_writable(hud, 0x2A8)) {
        MEM8(hud + 4) = 1; MEMF(hud + 8) = 4; MEMF(hud + 0x2A4) = 1;
    }
    unsigned state = 0;
    for (unsigned i = 0; i < 9; ++i) if (MEM8(hud + 0x10 + i * 0x48)) state |= 1u << i;
    state |= (MEM8(hud + 0x299) != 0) << 16;
    state |= (unsigned)MEM8(hud + 0x298) << 20;
    uint32_t players = MEM32(MEM32(0x87C79Cu) + 0x64);
    if (void_vm_readable(players + 0xC, 4)) {
        uint32_t controller = MEM32(players + 0xC);
        if (controller && void_vm_readable(controller + 0xC, 4)) {
            if (MEM32(controller + 0xC) == 17) state |= 14u << 24;
        }
    }
    return (int)state;
}

static int crashday_replay_select(unsigned item)
{
    uint32_t hud = crashday_replay_hud();
    if (hud && item == 9 && void_vm_writable(hud, 0x2D4)) {
        MEM8(hud + 0x299) = 0;
        return 0;
    }
    if (!hud || item >= 9 || !MEM8(hud + 0x10 + item * 0x48) || !void_vm_writable(hud, 0x2D4)) return 0;
    /* Popup choices are applied by the original replay update; other commands need Enter. */
    int popup = item >= 4 && item <= 7;
    MEM8(hud + 0x299) = (uint8_t)popup;
    if (popup) { MEMF(hud + 0x2A0) = 0; MEMF(hud + 0x2A4) = 1; }
    MEM8(hud + 0x298) = (uint8_t)item;
    MEM8(hud + 4) = 1;
    MEMF(hud + 8) = 4.0f;
    MEMF(hud + 0xC) = 0;
    return !popup;
}

static int crashday_replay_point(float x, float y)
{
    uint32_t hud = crashday_replay_hud(), renderer = MEM32(0x870260u);
    if (!hud || !renderer || !void_vm_readable(renderer + 0xE4, 4) ||
        !isfinite(x) || !isfinite(y) || x < 0 || x > 1 || y < 0 || y > 1 || !void_vm_writable(hud, 0x2D4)) return 0;
    if (!MEM8(hud + 4)) { MEM8(hud + 4) = 1; MEMF(hud + 8) = 4; MEMF(hud + 0xC) = 0; return 0; }
    float px = x * 640 * MEMF(renderer + 0xE4), py = y * 480;
    if (MEM8(hud + 0x299)) {
        uint32_t slot = hud + MEM8(hud + 0x298) * 0x48;
        uint32_t first = MEM32(slot + 0x3C), end = MEM32(slot + 0x40);
        if (!first || end < first || end - first > 24 * 256 || (end - first) % 24) return 0;
        unsigned count = (end - first) / 24;
        if (fabsf(px - MEMF(slot + 0x4C)) > MEMF(slot + 0x50) * .5f + 12) return 0;
        for (unsigned i = 0; i < count; ++i) if (fabsf(py - (397 - 15 * (float)(count - 1 - i))) <= 8) {
            /* Original Down sets ChangedValue and applies the selected camera/speed/player. */
            MEM16(slot + 0x48) = (uint16_t)((i + count - 1) % count);
            return 40;
        }
        return 0;
    }
    if (py < 410 || py > 466) return 0;
    int nearest = -1;
    float distance = 25;
    for (unsigned i = 0; i < 9; ++i) if (MEM8(hud + 0x10 + i * 0x48)) {
        float dx = fabsf(px - MEMF(hud + 0x4C + i * 0x48));
        if (dx < distance) { distance = dx; nearest = (int)i; }
    }
    return nearest >= 0 && crashday_replay_select((unsigned)nearest) ? 13 : 0;
}

static int crashday_editor_transform(float dx, float dy, float scale, float x, float y)
{
    if (!isfinite(dx) || !isfinite(dy) || !isfinite(scale) || !isfinite(x) || !isfinite(y) ||
        fabsf(dx) > 2 || fabsf(dy) > 2 || scale < .25f || scale > 4 || x < 0 || x > 1 || y < 0 || y > 1) return 0;
    uint32_t view = crashday_editor_view(), renderer = MEM32(0x870260u);
    if (!view || !void_vm_writable(view, 0x48) || !renderer || !void_vm_readable(renderer + 0xE4, 4)) return 0;
    float width = 640 * MEMF(renderer + 0xE4), zoom = MEMF(view + 0x3C);
    float minimum = MEMF(view + 0x40), maximum = MEMF(view + 0x44);
    if (!isfinite(width) || width <= 0 || !isfinite(zoom) || zoom <= 0 ||
        !isfinite(minimum) || !isfinite(maximum) || minimum <= 0 || maximum < minimum || maximum > 1000 ||
        !isfinite(MEMF(view + 0x24)) || !isfinite(MEMF(view + 0x2C)) ||
        !isfinite(MEMF(view + 0x10)) || !isfinite(MEMF(view + 0x14))) return 0;
    float next = fmaxf(minimum, fminf(maximum, zoom * scale));
    float px = x * width - MEMF(view + 0x10), py = y * 480 - MEMF(view + 0x14);
    float cx = MEMF(view + 0x24) + px / zoom - px / next - dx * width / next;
    float cz = MEMF(view + 0x2C) - py / zoom + py / next + dy * 480 / next;
    /* 004D1A80 applies the original map bounds on the next editor update. */
    MEMF(view + 0x24) = MEMF(view + 0x30) = cx;
    MEMF(view + 0x2C) = MEMF(view + 0x38) = cz;
    MEMF(view + 0x3C) = next;
    return 1;
}

static int crashday_ui_scene(uint32_t *out)
{
    if (cinematic_playing) return 16;
    uint32_t ui = MEM32(0x869418u);
    if (ui && void_vm_readable(ui, 4) && MEM32(ui) == 0x005221F0u && MEM8(0x8698E0u) == 5) return 15;
    uint32_t widgets = crashday_ui_container();
    if (out) *out = widgets;
    if (crashday_editor_view()) return 19;
    if (crashday_replay_hud()) return 20;
    if (!widgets) return MEM32(0x87C79Cu) ? crashday_racing_scene() : -1;
    uint32_t count = (uint16_t)MEM16(widgets + 0x30);
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t widget = MEM32(MEM32(widgets + 0x34) + i * 4);
        if (crashday_widget_name(widget, "btnContinueRace")) {
            uint32_t session = MEM32(0x8692E8u), renderer = MEM32(0x870260u);
            if (session && void_vm_readable(session + 0xB0, 1) && MEM8(session + 0xB0) == 1) return 14;
            uint32_t player = crashday_race_player();
            /* The race HUD owns pause/dialog state; these CUI buttons stay offscreen. */
            if (player && MEM8(player + 0x654)) return 7;
            float width = renderer && void_vm_readable(renderer + 0xE4, 4) ? 640 * MEMF(renderer + 0xE4) : 640;
            return void_vm_readable(widget, 0xB8) && MEM8(widget + 0x75) &&
                ((MEMF(widget + 0x78) >= 0 && MEMF(widget + 0x78) < width) ||
                 (MEMF(widget + 0xA8) >= 0 && MEMF(widget + 0xA8) < width)) ? 7 : crashday_racing_scene();
        }
        if (crashday_widget_name(widget, "lblGameObjective")) {
            return MEM8(0x855096u) == 0x66 ? 14 : 13;
        }
        if (crashday_widget_name(widget, "btnRestoreQuickChatDefaults")) return 12;
        if (crashday_widget_name(widget, "btnSingleplayerQuickRace")) return 0;
        if (crashday_widget_name(widget, "btnQuitOptions")) return 5;
        if (crashday_widget_name(widget, "btnNextCar")) return 4;
        if (crashday_widget_name(widget, "btnQuitCredits")) return 21;
        if (crashday_widget_name(widget, "btnQuitAdvControllerOptions")) return 22;
    }
    return 8;
}

int crashday_ui_scene_current(void) { return crashday_ui_scene(NULL); }

JNIEXPORT jint JNICALL Java_org_splitsecond_port_GameActivity_nativeRaceWeapons(JNIEnv *env, jclass type)
{
    (void)env; (void)type;
    if (!game_started) return 0;
    void_machine_enter();
    int available = crashday_race_weapons();
    void_machine_leave();
    return available;
}

JNIEXPORT jint JNICALL Java_org_splitsecond_port_GameActivity_nativeReplayState(JNIEnv *env, jclass type)
{
    (void)env; (void)type;
    if (!game_started) return 0;
    void_machine_enter();
    int state = crashday_replay_state();
    uint32_t hud = menu_debug ? crashday_replay_hud() : 0;
    if (hud) {
        static int last_state = -1, last_camera = -1, last_speed = -1, last_car = -1;
        static uint64_t next_log;
        int camera = MEM16(hud + 0x168), speed = MEM16(hud + 0x1B0), car = MEM16(hud + 0x1F8);
        uint32_t session = MEM32(0x8692E8u), replay = MEM32(0x87C7A4u);
        uint64_t now = void_perf_now_ns();
        if ((state != last_state || camera != last_camera || speed != last_speed || car != last_car || now >= next_log) &&
            void_vm_readable(session + 0xB4, 4) && void_vm_readable(replay + 0x4038, 1)) {
            void_log("[replay] state=%08X camera=%d speed=%d car=%d seconds=%.3f ended=%u mono_ns=%llu",
                (unsigned)state, camera, speed, car, MEMF(session + 0xB4), MEM8(replay + 0x4038), (unsigned long long)now);
            last_state = state; last_camera = camera; last_speed = speed; last_car = car;
            next_log = now + 500000000ull;
        }
    }
    void_machine_leave();
    return state;
}

JNIEXPORT jboolean JNICALL Java_org_splitsecond_port_GameActivity_nativeReplaySelect(JNIEnv *env, jclass type, jint item)
{
    (void)env; (void)type;
    if (!game_started) return JNI_FALSE;
    void_machine_enter();
    int selected = crashday_replay_select((unsigned)item);
    void_machine_leave();
    return selected ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jint JNICALL Java_org_splitsecond_port_GameActivity_nativeReplayPoint(JNIEnv *env, jclass type, jfloat x, jfloat y)
{
    (void)env; (void)type;
    if (!game_started) return 0;
    void_machine_enter();
    int selected = crashday_replay_point(x, y);
    void_machine_leave();
    return selected;
}

JNIEXPORT jboolean JNICALL Java_org_splitsecond_port_GameActivity_nativeEditorTransform(JNIEnv *env, jclass type,
    jfloat dx, jfloat dy, jfloat scale, jfloat x, jfloat y)
{
    (void)env; (void)type;
    if (!game_started) return JNI_FALSE;
    void_machine_enter();
    int changed = crashday_editor_transform(dx, dy, scale, x, y);
    void_machine_leave();
    return changed ? JNI_TRUE : JNI_FALSE;
}

static uint32_t gesture_widget, gesture_container, gesture_callback;
static struct { uint32_t widget, container, callback, selection; } scrolled_list;

int crashday_ui_list_detached(uint32_t widget)
{
    uint32_t ui = MEM32(0x869418u);
    return widget == scrolled_list.widget && ui && crashday_ui_container() == scrolled_list.container &&
        MEM32(ui) == scrolled_list.callback && void_vm_readable(widget, 0x220) &&
        MEM32(widget + 0x208) == scrolled_list.selection;
}

static int crashday_ui_list_scroll(int steps)
{
    uint32_t w = gesture_widget, ui = MEM32(0x869418u);
    if (!w || !ui || crashday_ui_container() != gesture_container || MEM32(ui) != gesture_callback ||
        !void_vm_writable(w, 0x220) || !crashday_widget_text(w) ||
        strncmp(crashday_widget_text(w), "lst", 3) || !MEM8(w + 0x74) || !MEM8(w + 0x75)) return 0;
    int count = (int)MEM32(w + 0x1F4), visible = (int)MEM32(w + 0x21C), first = (int)MEM32(w + 0x218);
    if (count < 0 || count > 100000 || visible <= 0 || visible > 100000 || first < 0 || first > count) return 0;
    int maximum = count > visible ? count - visible : 0;
    first -= steps;
    if (first < 0) first = 0;
    if (first > maximum) first = maximum;
    /* 004A07E0 draws from FirstVisible (+218); SelectedEntry (+208) stays untouched. */
    MEM32(w + 0x218) = (uint32_t)first;
    scrolled_list.widget = w; scrolled_list.container = gesture_container;
    scrolled_list.callback = gesture_callback; scrolled_list.selection = MEM32(w + 0x208);
    return 1;
}

static void crashday_ui_snap_pointer(float *x, float *y)
{
    uint32_t widgets = crashday_ui_container(), renderer = MEM32(0x870260u);
    if (!widgets || !renderer || !void_vm_readable(renderer + 0xE4, 4)) return;
    float width = 640 * MEMF(renderer + 0xE4);
    if (!isfinite(width) || width < 640) return;
    float px = *x * width, py = *y * 480, best = INFINITY, tx = px, ty = py;
    uint32_t view = crashday_editor_view();
    if (view && px >= MEMF(view) && px < MEMF(view + 8) && py >= MEMF(view + 4) && py < MEMF(view + 12)) return;
    uint32_t result_continue = 0;
    unsigned count = (uint16_t)MEM16(widgets + 0x30);
    for (unsigned i = 0; i < count; ++i) {
        uint32_t w = MEM32(MEM32(widgets + 0x34) + i * 4);
        const char *name = crashday_widget_text(w);
        if (!name || (strncmp(name, "btn", 3) && strncmp(name, "chk", 3) && strncmp(name, "swt", 3)) ||
            !void_vm_readable(w, 0x88) || !MEM8(w + 0x74) || !MEM8(w + 0x75)) continue;
        float left = MEMF(w + 0x78), top = MEMF(w + 0x7C), rw = MEMF(w + 0x80), rh = MEMF(w + 0x84);
        int car_button = !strcmp(name, "btnLastCar") || !strcmp(name, "btnNextCar");
        if (car_button && isfinite(left) && isfinite(rw)) {
            float right = fminf(width, left + rw);
            left = fmaxf(0, left); rw = right - left;
        }
        if (!isfinite(left) || !isfinite(top) || !isfinite(rw) || !isfinite(rh) || rw < 2 || rh < 2 ||
            left < 0 || top < 0 || left + rw > width || top + rh > 480) continue;
        if (!strcmp(name, "btnContinueFromHighscore") || !strcmp(name, "btnContinueFromStats")) result_continue = w;
        float cx = fmaxf(left, fminf(left + rw, px)), cy = fmaxf(top, fminf(top + rh, py));
        float dx = cx - px, dy = cy - py, distance = dx * dx + dy * dy;
        float margin = car_button ? 48 : 10;
        if (fabsf(dx) <= margin && fabsf(dy) <= margin && distance < best) {
            best = distance;
            /* Center car arrows so conversion to the guest's coarser cursor cannot round outside. */
            tx = car_button ? left + rw * .5f : fmaxf(left + 1, fminf(left + rw - 1, px));
            ty = car_button ? top + rh * .5f : fmaxf(top + 1, fminf(top + rh - 1, py));
        }
    }
    if (!isfinite(best) && result_continue) {
        tx = MEMF(result_continue + 0x78) + MEMF(result_continue + 0x80) * .5f;
        ty = MEMF(result_continue + 0x7C) + MEMF(result_continue + 0x84) * .5f;
    }
    *x = tx / width; *y = ty / 480;
}

JNIEXPORT jint JNICALL Java_org_splitsecond_port_GameActivity_nativeMenuControl(JNIEnv *env, jclass type, jfloat x, jfloat y)
{
    (void)env; (void)type;
    if (!game_started || !isfinite(x) || !isfinite(y) || x < 0 || x > 1 || y < 0 || y > 1) return 0;
    void_machine_enter();
    gesture_widget = 0;
    crashday_ui_snap_pointer(&x, &y);
    uint32_t widgets = crashday_ui_container(), ui = MEM32(0x869418u), renderer = MEM32(0x870260u);
    int kind = 0;
    if (widgets && renderer && void_vm_readable(renderer + 0xE4, 4)) {
        if (crashday_ui_scene(NULL) == 4) {
            gesture_container = widgets; gesture_callback = MEM32(ui);
        }
        float px = x * 640 * MEMF(renderer + 0xE4), py = y * 480;
        if (menu_debug) void_log("[ui] touch %.1f %.1f scene=%d cursor=%u,%u mode=%08X warp=%u focus=%08X/%08X page=%08X/%08X",
            px, py, crashday_ui_scene(NULL), MEM32(MEM32(0x870268u)+0x18), MEM32(MEM32(0x870268u)+0x1C),
            MEM32(0x926A2Cu), MEM32(0x926A30u), MEM32(0x926A0Cu), MEM32(0x925FD0u), MEM32(ui+0x54), MEM32(ui+0x58));
        unsigned count = (uint16_t)MEM16(widgets + 0x30);
        for (unsigned i = 0; i < count; ++i) {
            uint32_t w = MEM32(MEM32(widgets + 0x34) + i * 4);
            const char *name = crashday_widget_text(w);
            if (menu_debug && name && crashday_widget_name(w, "btnContinueRace"))
                void_log("[ui] pause tap %.1f %.1f control %.1f %.1f caption %.1f %.1f cursor %u %u relative=%u", px, py,
                    MEMF(w+0x78), MEMF(w+0x7C), MEMF(w+0xA8), MEMF(w+0xAC),
                    MEM32(MEM32(0x870268u)+0x18), MEM32(MEM32(0x870268u)+0x1C), MEM32(0x926A30u));
            if (!name || !void_vm_readable(w, 0x88) || !MEM8(w + 0x74) || !MEM8(w + 0x75) ||
                py < MEMF(w + 0x7C) || py >= MEMF(w + 0x7C) + MEMF(w + 0x84)) continue;
            int candidate = !strncmp(name, "sld", 3) ? 1 : !strncmp(name, "swt", 3) ? 2 : !strncmp(name, "lst", 3) ? 3 : 0;
            if (!candidate || (candidate != 2 && (px < MEMF(w + 0x78) || px >= MEMF(w + 0x78) + MEMF(w + 0x80)))) continue;
            gesture_widget = w; gesture_container = widgets; gesture_callback = MEM32(ui); kind = candidate;
            break;
        }
        uint32_t view = crashday_editor_view();
        if (view) {
            if (px >= MEMF(view) && px < MEMF(view + 8) && py >= MEMF(view + 4) && py < MEMF(view + 12)) kind = 4;
            else if (px < MEMF(view) && py >= 140 && py < 425) kind = 5;
        }
    }
    void_machine_leave();
    return kind;
}

JNIEXPORT jboolean JNICALL Java_org_splitsecond_port_GameActivity_nativeMenuOption(JNIEnv *env, jclass type, jint direction)
{
    (void)env; (void)type;
    if (!game_started || (direction != -1 && direction != 1)) return JNI_FALSE;
    void_machine_enter();
    uint32_t w = gesture_widget, ui = MEM32(0x869418u), widgets = crashday_ui_container(), renderer = MEM32(0x870260u);
    int car = !gesture_widget && crashday_ui_scene(NULL) == 4;
    if (car && widgets) {
        w = 0;
        unsigned count = (uint16_t)MEM16(widgets + 0x30);
        for (unsigned i = 0; i < count; ++i) {
            uint32_t candidate = MEM32(MEM32(widgets + 0x34) + i * 4);
            if (crashday_widget_name(candidate, direction > 0 ? "btnNextCar" : "btnLastCar")) { w = candidate; break; }
        }
    }
    const char *name = crashday_widget_text(w);
    int ok = widgets && widgets == gesture_container && ui && MEM32(ui) == gesture_callback && name &&
        (car || !strncmp(name, "swt", 3)) &&
        void_vm_readable(w, 0x88) && MEM8(w + 0x74) && MEM8(w + 0x75) && renderer && void_vm_readable(renderer + 0xE4, 4);
    if (ok) {
        int width, height; void_input_screen_size(&width, &height);
        float aspect = MEMF(renderer + 0xE4);
        float x = MEMF(w + 0x78) + MEMF(w + 0x80) * (car ? .5f : direction > 0 ? .94f : .06f);
        float y = MEMF(w + 0x7C) + MEMF(w + 0x84) * .5f;
        ok = isfinite(x) && isfinite(y) && isfinite(aspect) && aspect >= 1;
        if (ok) {
            void_input_mouse_warp((int)(x * width / (640 * aspect)), (int)(y * height / 480));
            void_input_mouse_button(0, 1); void_input_mouse_button(0, 0);
        }
    }
    void_machine_leave();
    return ok ? JNI_TRUE : JNI_FALSE;
}

static int menu_scale = 100, menu_scroll_steps, menu_scrollable;
static struct {
    uint32_t ui, container, list, callback, count;
    int applied_scale;
    float scroll, maximum, top, bottom;
    struct { uint32_t widget; float bounds[4], caption[4], controller_shift; uint8_t visible; } rows[256];
} menu_layout;

static _Thread_local float menu_draw_scale = 1;
static _Thread_local uint32_t menu_draw_widget;
static pthread_mutex_t settings_caption_lock = PTHREAD_MUTEX_INITIALIZER;
static char settings_caption[512] = "ADDITIONAL SETTINGS";

static float settings_entry_y(uint32_t widget)
{
    float top = MEMF(widget + 0x7C), height = MEMF(widget + 0x84);
    if (!isfinite(top) || !isfinite(height) || height <= 0) return NAN;
    float y = fminf(top + height * 1.3f, 420 - height);
    return y >= top + height ? y : NAN;
}

JNIEXPORT void JNICALL Java_org_splitsecond_port_GameActivity_nativeSettingsCaption(JNIEnv *env, jclass type, jstring text)
{
    (void)type;
    if (!text) return;
    const char *value = (*env)->GetStringUTFChars(env, text, NULL);
    if (!value) return;
    size_t size = strlen(value);
    if (size && size < sizeof settings_caption) {
        pthread_mutex_lock(&settings_caption_lock);
        memcpy(settings_caption, value, size + 1);
        pthread_mutex_unlock(&settings_caption_lock);
    }
    (*env)->ReleaseStringUTFChars(env, text, value);
}

void crashday_ui_draw_begin(uint32_t widget)
{
    menu_draw_widget = widget;
    menu_draw_scale = 1;
    for (unsigned i = 0; i < menu_layout.count; ++i) {
        const float *b = menu_layout.rows[i].bounds;
        if (menu_layout.rows[i].widget == widget && b[1] >= 100 && b[3] > 0 && b[3] <= 45) {
            menu_draw_scale = __atomic_load_n(&menu_scale, __ATOMIC_ACQUIRE) / 100.0f;
            break;
        }
    }
}

void crashday_ui_draw_end(void)
{
    uint32_t w = menu_draw_widget;
    menu_draw_widget = 0;
    if (crashday_widget_name(w, "btnCredits") && crashday_ui_scene(NULL) == 5 &&
        void_vm_writable(w, 0x198) && void_vm_readable(MEM32(w), 16)) {
        float y = settings_entry_y(w);
        float h = MEMF(w + 0x84);
        uint32_t draw = MEM32(MEM32(w) + 12);
        if (isfinite(y) && isfinite(h) && y >= 100 && h > 0 && y + h <= 420 && void_dispatch_find(draw)) {
            static uint32_t caption;
            if (!caption) caption = void_galloc(sizeof settings_caption);
            if (caption) {
                uint8_t saved_caption[24], visible = MEM8(w + 0x75);
                float bounds[4], text_bounds[4];
                memcpy(saved_caption, GPTR(w + 0x180), 24);
                memcpy(bounds, GPTR(w + 0x78), 16);
                memcpy(text_bounds, GPTR(w + 0xA8), 16);
                pthread_mutex_lock(&settings_caption_lock);
                size_t size = strlen(settings_caption);
                memcpy(GPTR(caption), settings_caption, size + 1);
                pthread_mutex_unlock(&settings_caption_lock);
                memset(GPTR(w + 0x180), 0, 24);
                MEM32(w + 0x180) = caption; MEM32(w + 0x190) = (uint32_t)size;
                MEM32(w + 0x194) = sizeof settings_caption - 1;
                MEMF(w + 0x7C) = y; MEMF(w + 0xAC) = text_bounds[1] + y - bounds[1];
                MEM8(w + 0x75) = 1;
                /* Use the original widget/font, then restore its caption and all guest registers. */
                void_regs regs; void_regs_save(&regs);
#ifdef RECOMP_X87_WINDOW
                double fp[RECOMP_X87_SLOTS]; int64_t integers[RECOMP_X87_SLOTS]; int sp = g_fp_sp;
                memcpy(fp, g_st_win, sizeof fp); memcpy(integers, g_st_i64_win, sizeof integers);
#endif
                uint32_t args[3] = {0, 0, 0};
                void_call_guest_this(draw, w, 3, args);
#ifdef RECOMP_X87_WINDOW
                g_fp_sp = sp; memcpy(g_st_win, fp, sizeof fp); memcpy(g_st_i64_win, integers, sizeof integers);
#endif
                void_regs_load(&regs);
                memcpy(GPTR(w + 0x180), saved_caption, 24);
                memcpy(GPTR(w + 0x78), bounds, 16); memcpy(GPTR(w + 0xA8), text_bounds, 16);
                MEM8(w + 0x75) = visible;
            }
        }
    }
    menu_draw_scale = 1;
}

float crashday_ui_text_begin(unsigned kind)
{
    float scale = menu_draw_scale;
    menu_draw_scale = 1;
    if (scale == 1 || !void_vm_writable(g_esp, 24)) return scale;
    uint32_t font = MEM32(g_esp + (kind == 1 ? 4 : 8)) & 255u;
    uint32_t renderer = MEM32(0x870260u), metric = renderer + font * 0x1434u + 0x1AC0u;
    if (!renderer || font > 7 || !void_vm_readable(metric, 4)) return scale;
    float height = kind == 2 ? g_xmm[3].f32[0] : MEMF(g_esp + (kind == 0 ? 12 : 20));
    if (height == 0) height = MEMF(metric);
    if (isfinite(height) && height > 0 && height <= 256) {
        if (kind == 2) g_xmm[3].f32[0] = height * scale;
        else MEMF(g_esp + (kind == 0 ? 12 : 20)) = height * scale;
    }
    return scale;
}

void crashday_ui_text_end(float scale) { menu_draw_scale = scale; }

void crashday_ui_layout_reset(void)
{
    /* Page/group changes and dynamic lists must start from unscaled widgets. */
    uint32_t widgets = crashday_ui_container(), ui = MEM32(0x869418u);
    if (widgets && menu_layout.ui == ui && menu_layout.container == widgets &&
        menu_layout.list == MEM32(widgets + 0x34) && menu_layout.callback == MEM32(ui) &&
        menu_layout.count == (uint16_t)MEM16(widgets + 0x30)) {
        for (unsigned i = 0; i < menu_layout.count; ++i) {
            uint32_t w = menu_layout.rows[i].widget;
            const float *b = menu_layout.rows[i].bounds;
            if (!w || !void_vm_writable(w, 0xB8) || b[1] < 100 || b[3] <= 0 || b[3] > 45) continue;
            memcpy(GPTR(w + 0x78), b, 16);
            memcpy(GPTR(w + 0xA8), menu_layout.rows[i].caption, 16);
            MEMF(w + 0x7C) -= menu_layout.rows[i].controller_shift;
            MEMF(w + 0xAC) -= menu_layout.rows[i].controller_shift;
            MEM8(w + 0x75) = menu_layout.rows[i].visible;
        }
    }
    memset(&menu_layout, 0, sizeof menu_layout);
    __atomic_store_n(&menu_scroll_steps, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&menu_scrollable, 0, __ATOMIC_RELEASE);
}

void crashday_ui_prepare(void)
{
    uint32_t widgets = crashday_ui_container(), ui = MEM32(0x869418u);
    int scene = crashday_ui_scene(NULL);
    float factor = __atomic_load_n(&menu_scale, __ATOMIC_ACQUIRE) / 100.0f;
    /* Page initializers can tick the GUI before its callback and layout are final. */
    if (ui && void_vm_readable(ui + 0x39, 1) && MEM8(ui + 0x39)) return;
    if (!widgets || scene == 7 || scene == 9 || scene == 13 || scene == 14) {
        menu_layout.count = 0;
        __atomic_store_n(&menu_scrollable, 0, __ATOMIC_RELEASE);
        return;
    }
    uint32_t count = (uint16_t)MEM16(widgets + 0x30), list = MEM32(widgets + 0x34);
    if (count > 256) return;
    if (menu_layout.ui != ui || menu_layout.container != widgets || menu_layout.list != list ||
        menu_layout.callback != MEM32(ui) || menu_layout.count != count) {
        memset(&menu_layout, 0, sizeof menu_layout);
        menu_layout.ui = ui; menu_layout.container = widgets; menu_layout.list = list;
        menu_layout.callback = MEM32(ui); menu_layout.count = count;
        __atomic_store_n(&menu_scroll_steps, 0, __ATOMIC_RELEASE);
        for (unsigned i = 0; i < count; ++i) {
            uint32_t w = MEM32(list + i * 4);
            if (!void_vm_readable(w, 0xB8)) continue;
            menu_layout.rows[i].widget = w;
            memcpy(menu_layout.rows[i].bounds, GPTR(w + 0x78), 16);
            memcpy(menu_layout.rows[i].caption, GPTR(w + 0xA8), 16);
            menu_layout.rows[i].visible = MEM8(w + 0x75);
            const char *name = crashday_widget_text(w);
            if (scene == 22 && name && (!strncmp(name, "sld", 3) || !strncmp(name, "swt", 3))) {
                /* The XInput page parks its original axis controls 600 units offscreen. */
                float shift = menu_layout.rows[i].bounds[1] >= 600 ? -540 : 60;
                menu_layout.rows[i].controller_shift = shift;
                menu_layout.rows[i].bounds[1] += shift;
                menu_layout.rows[i].caption[1] += shift;
                menu_layout.rows[i].visible = MEM8(w + 0x74) != 0;
            }
        }
    }
    uint32_t renderer = MEM32(0x870260u);
    float width = renderer && void_vm_readable(renderer + 0xE4, 4) ? 640 * MEMF(renderer + 0xE4) : 640;
    if (!isfinite(width) || width < 640) width = 640;
    menu_layout.maximum = 0;
    menu_layout.top = 100;
    menu_layout.bottom = 420;
    float inset = void_vm_readable(0x85502Cu, 4) ? MEMF(0x85502Cu) * .5f : 0;
    if (!isfinite(inset) || inset < 0 || inset > 64) inset = 0;
    for (unsigned i = 0; i < count; ++i) {
        const float *b = menu_layout.rows[i].bounds;
        const char *name = crashday_widget_text(menu_layout.rows[i].widget);
        if (name && !strncmp(name, "frm", 3) && b[1] >= 90 && b[3] >= 200 && b[3] <= 330) {
            /* 00484AF0 clips at half the border and fades the next 10 units. */
            menu_layout.top = fmaxf(menu_layout.top, b[1] + inset);
            menu_layout.bottom = fminf(menu_layout.bottom, b[1] + b[3] - inset - 10);
        }
    }
    if (scene == 22) menu_layout.top = fmaxf(menu_layout.top, 182);
    for (unsigned i = 0; i < count; ++i) {
        const float *b = menu_layout.rows[i].bounds;
        if (menu_layout.rows[i].visible && b[1] >= 100 && b[3] > 0 && b[3] <= 45)
            menu_layout.maximum = fmaxf(menu_layout.maximum, 100 + (b[1] - 100 + b[3]) * factor - menu_layout.bottom);
        if (scene == 5 && crashday_widget_name(menu_layout.rows[i].widget, "btnCredits"))
            menu_layout.maximum = fmaxf(menu_layout.maximum, 100 + (b[1] - 100 + b[3] * 2.3f) * factor - menu_layout.bottom);
    }
    if (factor == 1 && menu_layout.maximum == 0) {
        if (menu_layout.applied_scale > 100) for (unsigned i = 0; i < count; ++i) {
            uint32_t w = menu_layout.rows[i].widget;
            if (!w || !void_vm_writable(w, 0xB8)) continue;
            memcpy(GPTR(w + 0x78), menu_layout.rows[i].bounds, 16);
            memcpy(GPTR(w + 0xA8), menu_layout.rows[i].caption, 16);
            MEM8(w + 0x75) = menu_layout.rows[i].visible;
        }
        menu_layout.applied_scale = 100;
        menu_layout.scroll = 0;
        __atomic_store_n(&menu_scrollable, 0, __ATOMIC_RELEASE);
        return;
    }
    int steps = __atomic_exchange_n(&menu_scroll_steps, 0, __ATOMIC_ACQ_REL);
    menu_layout.scroll = fmaxf(0, fminf(menu_layout.maximum, menu_layout.scroll - steps * 24));
    __atomic_store_n(&menu_scrollable, menu_layout.maximum > 0, __ATOMIC_RELEASE);
    for (unsigned i = 0; i < count; ++i) {
        uint32_t w = menu_layout.rows[i].widget;
        const float *b = menu_layout.rows[i].bounds;
        if (!w || !void_vm_writable(w, 0xB8) || !isfinite(b[0]) || !isfinite(b[1]) ||
            !isfinite(b[2]) || !isfinite(b[3])) continue;
        if (b[1] < 100 || b[3] <= 0 || b[3] > 45) continue;
        float left = 16, right = width - 16;
        uint32_t parent = MEM32(w + 0x58);
        if (parent && void_vm_readable(parent, 0x88)) {
            /* Original parent clipping fades the first ten units inside its border. */
            float inner_left = fmaxf(left, MEMF(parent + 0x78) + inset + 10);
            float inner_right = fminf(right, MEMF(parent + 0x78) + MEMF(parent + 0x80) - inset - 10);
            if (isfinite(inner_left) && isfinite(inner_right) && inner_right > inner_left) {
                left = inner_left; right = inner_right;
            }
        }
        float rect[4] = {b[0], 100 + (b[1] - 100) * factor - menu_layout.scroll,
            fminf(b[2], right - left), b[3] * factor};
        const char *name = crashday_widget_text(w);
        if (name && !strncmp(name, "btn", 3)) {
            rect[2] = fminf(b[2] * factor, right - left);
            if (b[0] > width * .25f) rect[0] += (b[2] - rect[2]) / 2;
        }
        rect[0] = fmaxf(left, fminf(right - rect[2], rect[0]));
        memcpy(GPTR(w + 0x78), rect, 16);
        /* The caption rectangle can be in the left column of a right-column control. */
        const float *c = menu_layout.rows[i].caption;
        float caption[4] = {c[0] + rect[0] - b[0], 100 + (c[1] - 100) * factor - menu_layout.scroll,
            c[2] + rect[2] - b[2], c[3] * factor};
        memcpy(GPTR(w + 0xA8), caption, 16);
        MEM8(w + 0x75) = menu_layout.rows[i].visible && rect[1] >= menu_layout.top && rect[1] + rect[3] <= menu_layout.bottom;
    }
    menu_layout.applied_scale = (int)lroundf(factor * 100);
}

JNIEXPORT jfloatArray JNICALL Java_org_splitsecond_port_GameActivity_nativeSettingsEntry(JNIEnv *env, jclass type)
{
    (void)type;
    if (!game_started) return NULL;
    float bounds[4] = {.04f, .61f, .56f, .055f};
    void_machine_enter();
    uint32_t widgets = crashday_ui_container(), renderer = MEM32(0x870260u);
    if (widgets && renderer && void_vm_readable(renderer + 0xE4, 4)) {
        float width = 640 * MEMF(renderer + 0xE4);
        uint32_t count = (uint16_t)MEM16(widgets + 0x30);
        for (unsigned i = 0; i < count; ++i) {
            uint32_t w = MEM32(MEM32(widgets + 0x34) + i * 4);
            if (!crashday_widget_name(w, "btnCredits") || !void_vm_readable(w, 0x88) || !isfinite(width) || width < 640) continue;
            bounds[0] = MEMF(w + 0x78) / width;
            bounds[1] = settings_entry_y(w) / 480;
            bounds[2] = fmaxf(.56f, MEMF(w + 0x80) / width);
            bounds[3] = MEMF(w + 0x84) / 480;
            break;
        }
    }
    void_machine_leave();
    jfloatArray result = (*env)->NewFloatArray(env, 4);
    if (result) (*env)->SetFloatArrayRegion(env, result, 0, 4, bounds);
    return result;
}

JNIEXPORT void JNICALL Java_org_splitsecond_port_GameActivity_nativeUiScale(JNIEnv *env, jclass type, jint percent)
{
    (void)env; (void)type;
    if (percent == 100 || percent == 125 || percent == 150) __atomic_store_n(&menu_scale, percent, __ATOMIC_RELEASE);
}

JNIEXPORT jboolean JNICALL Java_org_splitsecond_port_GameActivity_nativeMenuScroll(JNIEnv *env, jclass type, jint steps)
{
    (void)env; (void)type;
    if (!game_started || !steps || steps < -16 || steps > 16) return JNI_FALSE;
    void_machine_enter();
    int list = crashday_ui_list_scroll(steps);
    void_machine_leave();
    if (list) return JNI_TRUE;
    if (!__atomic_load_n(&menu_scrollable, __ATOMIC_ACQUIRE)) return JNI_FALSE;
    __atomic_add_fetch(&menu_scroll_steps, steps, __ATOMIC_RELEASE);
    return JNI_TRUE;
}

static uint32_t editor_request_epoch;

void crashday_text_editor_request(uint32_t epoch)
{
    __atomic_store_n(&editor_request_epoch, epoch, __ATOMIC_RELEASE);
}

void crashday_text_editor_at_cursor(void)
{
    uint32_t epoch = __atomic_load_n(&editor_request_epoch, __ATOMIC_ACQUIRE);
    if (!epoch) return;
    __atomic_store_n(&editor_request_epoch, 0, __ATOMIC_RELEASE);
    if (!game_started || void_audio_pause_state() & 1u) return;
    uint32_t widgets = 0;
    crashday_ui_scene(&widgets);
    uint32_t ui = widgets ? MEM32(0x869418u) : 0;
    float x = ui && void_vm_readable(ui + 0x26Cu, 8) ? MEMF(ui + 0x26Cu) : -1.0f;
    float y = ui && void_vm_readable(ui + 0x270u, 4) ? MEMF(ui + 0x270u) : -1.0f;
    if (!ui || !void_vm_readable(ui + 0x26Cu, 8) || !isfinite(x) || !isfinite(y)) return;
    uint32_t count = (uint16_t)MEM16(widgets + 0x30);
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t widget = MEM32(MEM32(widgets + 0x34) + i * 4);
        if (!void_vm_readable(widget, 0x88) || MEM32(widget) != 0x007E5EF0u ||
            !MEM8(widget + 0x74) || !MEM8(widget + 0x75) || MEM8(widget + 0x76)) continue;
        float left = MEMF(widget + 0x78), top = MEMF(widget + 0x7C);
        float right = left + MEMF(widget + 0x80), bottom = top + MEMF(widget + 0x84);
        if (!isfinite(left) || !isfinite(top) || !isfinite(right) || !isfinite(bottom) ||
            x < left || x >= right || y < top || y >= bottom || !void_dispatch_find(0x0049DE40u)) continue;
        uint32_t kind = 3;
        g_ecx = widget;
        g_edx = 0;
        void_call_guest(0x0049DE40u, 1, &kind, 1);
        return;
    }
}

/* Split/Second's GameLogicNew state machine, not the retained Crashday UI.
 * 004A974A installs world->logic (+E4); 004473A8 dispatches state +10
 * through +24[index]. RTTI: BAA08C = cGameStateRacing, BAA0C4 =
 * cGameStateRaceGridCountDown. InGameUI D5A170 +8 is 2/3 during
 * pause entry/active (00799760), cleared by Resume (00799710); +48 is
 * the RTTI cPauseMenu object. All reads are under the VM lock. */
static uint32_t ss_ui_u32(uint32_t address)
{
    return address && address <= UINT32_MAX-4 && void_vm_readable(address,4) ? MEM32(address) : 0;
}
static uint32_t ss_race_logic_state;   /* vtable of the present race state, for ss_race.c */
static int ss_touch_scene_guest(void)
{
    /* InGameRunState +14, assigned by 00413CF8 and cleared by 00417EC2.
     * D584AC+8 is the UI context, not this race world. */
    uint32_t world=ss_ui_u32(0xD5A1C8u);
    uint32_t logic = world && world < UINT32_MAX-0xE4u ? ss_ui_u32(world+0xE4u) : 0;
    uint32_t state = 0xffffffffu, vt = 0;
    if (logic && logic < UINT32_MAX-0x60u && ss_ui_u32(logic)==0xBA9A8Cu) {
        state=ss_ui_u32(logic+0x10u);
        if (state<11) vt=ss_ui_u32(ss_ui_u32(logic+0x24u+state*4u));
    }
    ss_race_logic_state=vt;
    uint32_t hud=ss_ui_u32(0xD5A170u);
    uint32_t hud_state=hud && hud<UINT32_MAX-8 ? ss_ui_u32(hud+8) : 0;
    int paused=hud_state==2 || hud_state==3;
    /* HUD 1 is the race-update arm (0079AE9A), not a menu. */
    int scene=(vt==0xBAA08Cu || vt==0xBAA0C4u) ? (paused?7:(hud_state==4 || hud_state==5)?0:9) : 0;
    static uint32_t previous_state=0xfffffffeu;
    static int previous_scene=-2;
    if (state!=previous_state || scene!=previous_scene) {
        void_log("[touchscene] world=%08X logic=%08X state=%u vtable=%08X hud=%u paused=%d scene=%d",
            world,logic,state,vt,hud_state,paused,scene);
        previous_state=state; previous_scene=scene;
    }
    return scene;
}

JNIEXPORT jint JNICALL Java_org_splitsecond_port_GameActivity_nativeTouchScene(JNIEnv *env, jclass type)
{
    (void)env; (void)type;
    uint32_t snapshot = atomic_load_explicit(&ss_ui_snapshot, memory_order_acquire);
    return snapshot & 0x100u ? (jint)(snapshot & 15u) : -1;
}

JNIEXPORT jint JNICALL Java_org_splitsecond_port_GameActivity_nativeUiScene(JNIEnv *env, jclass type)
{
    (void)env;
    (void)type;
    if (!game_started || !__atomic_load_n(&frame_ready, __ATOMIC_ACQUIRE)) return -1;
    void_machine_enter();
    int scene = crashday_ui_scene(NULL);
    static int previous_scene = -99;
    static uint64_t loading_started;
    if (scene != previous_scene) {
        /* The shadow-bake indexes belong to one scene's meshes (crashday_shadow.c). */
        extern void crashday_shadow_reset(void);
        crashday_shadow_reset();
        if (scene == 13) loading_started = void_perf_now_ns();
        if (scene == 14 && loading_started) {
            void_log("[loading] race ready after %.3f seconds", (double)(void_perf_now_ns() - loading_started) / 1e9);
            loading_started = 0;
        }
        if (scene == 0 || scene == 5) loading_started = 0;
        if (menu_debug) {
            char cwd[1024]; void_cwd_get(cwd, sizeof cwd);
            void_log("[ui] scene=%d cwd=%s", scene, cwd);
        }
        previous_scene = scene;
    }
    static uint32_t logged_ui;
    uint32_t ui = MEM32(0x869418u), widgets = crashday_ui_container();
    uint32_t page = widgets ? MEM32(widgets + 0x34) ^ MEM32(ui) : 0;
    if (menu_debug && page != logged_ui && widgets) {
        logged_ui = page;
        void_log("[ui] page %08X scene=%d progress=%u relative=%u", ui, scene, MEM8(0x855096u), MEM32(0x926A30u));
        uint32_t count = (uint16_t)MEM16(widgets + 0x30);
        for (uint32_t i = 0; i < count; ++i) {
            uint32_t w = MEM32(MEM32(widgets + 0x34) + i * 4);
            if (!void_vm_readable(w, 0x1A4)) continue;
            uint32_t length = MEM32(w + 0x30), name = length < 16 ? w + 0x20 : MEM32(w + 0x20);
            if (length > 127 || !void_vm_readable(name, length + 1) || MEM8(name + length)) continue;
            void_log("[ui] %08X %08X %.1f %.1f %.1f %.1f %u/%u %s", w, MEM32(w),
                MEMF(w+0x78), MEMF(w+0x7C), MEMF(w+0x80), MEMF(w+0x84), MEM8(w+0x74), MEM8(w+0x75), (char *)GPTR(name));
        }
    }
    void_machine_leave();
    return scene;
}

JNIEXPORT jboolean JNICALL Java_org_splitsecond_port_GameActivity_nativeRaceCountdown(JNIEnv *env, jclass type)
{
    (void)env;
    (void)type;
    if (!game_started) return JNI_FALSE;
    void_machine_enter();
    uint32_t session = MEM32(0x8692E8u);
    int countdown = 0;
    if (session && void_vm_readable(session, 0xB8) && MEM8(session + 0xB0) != 4) {
        // Original countdown HUD at 0x005B03F2 uses the race clock's final three negative seconds.
        float clock = MEMF(session + 0xB4);
        countdown = isfinite(clock) && clock > -3.f && clock < 0.f;
    }
    void_machine_leave();
    return countdown ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jlong JNICALL Java_org_splitsecond_port_GameActivity_nativeUiFrame(JNIEnv *env, jclass type)
{
    (void)env; (void)type;
    return 0;
}

static int ss_text_editor_guest(void)
{
    /* WM_CHAR reaches the frontend through 0040E3F3 -> 004D5AC0 even
     * with no E77C listener. BB144C is RTTI Frontend::cSearchScreen:
     * the original profile-name dialog (menu ID 27h), lifecycle +58=2.
     * The context's +54 index selects the current menu from +0C[]. */
    uint32_t input=ss_ui_u32(0xD57D68u);
    uint32_t context=ss_ui_u32(0xD584ACu), menu=0;
    if (context && context<UINT32_MAX-0x60u) {
        uint32_t index=ss_ui_u32(context+0x54u);
        if (index<20) menu=ss_ui_u32(context+0xCu+index*4);
    }
    uint32_t listener=input && input<UINT32_MAX-0xE780u ? ss_ui_u32(input+0xE77Cu) : 0;
    int search=menu && menu<UINT32_MAX-0x5Cu && ss_ui_u32(menu)==0xBB144Cu && ss_ui_u32(menu+0x58u)==2;
    int wanted=input && input<UINT32_MAX-0xE780u && void_vm_readable(input+0xE514u,1) &&
        MEM8(input+0xE514u) && (listener || search);
    static int previous=-1;
    if (wanted!=previous) {
        void_log("[textentry] wanted=%d menu=%08X search=%d listener=%08X",wanted,menu,search,listener);
        previous=wanted;
    }
    return wanted;
}

/* Called by the guest presenter with the machine held, before pacing. */
void ss_ui_publish_present(void)
{
    int scene = ss_touch_scene_guest();
    int wanted = ss_text_editor_guest();
    extern void ss_race_publish(int scene, uint32_t logic_state, int often);
    ss_race_publish(scene, ss_race_logic_state, menu_debug);
    extern void ss_camera_log(int driving, uint32_t world, int often);
    ss_camera_log(scene == 9, MEM32(0xD5A1C8), menu_debug);
    atomic_store_explicit(&ss_ui_snapshot, 0x100u | (uint32_t)scene |
        (wanted ? 0x10u : 0), memory_order_release);
}

JNIEXPORT jboolean JNICALL Java_org_splitsecond_port_GameActivity_nativeTextEditorWanted(JNIEnv *env, jclass type)
{
    (void)env; (void)type;
    uint32_t snapshot = atomic_load_explicit(&ss_ui_snapshot, memory_order_acquire);
    return (snapshot & 0x110u) == 0x110u ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT void JNICALL Java_org_splitsecond_port_GameActivity_nativeTextEditorClose(JNIEnv *env, jclass type)
{
    (void)env;
    (void)type;
    if (!game_started || void_audio_pause_state() & 1u) return;
    void_machine_enter();
    uint32_t widgets = 0;
    crashday_ui_scene(&widgets);
    if (widgets) {
        uint32_t count = (uint16_t)MEM16(widgets + 0x30);
        for (uint32_t i = 0; i < count; ++i) {
            uint32_t widget = MEM32(MEM32(widgets + 0x34) + i * 4);
            if (!void_vm_readable(widget, 0x88) || MEM32(widget) != 0x007E5EF0u || !MEM8(widget + 0x76)) continue;
            uint32_t kind = 3;
            g_ecx = widget;
            g_edx = 0;
            void_call_guest(0x0049DE40u, 1, &kind, 1);
            break;
        }
    }
    void_machine_leave();
}

JNIEXPORT void JNICALL Java_org_splitsecond_port_GameActivity_nativeKey(JNIEnv *env, jclass type, jint vk, jboolean down)
{
    (void)env;
    (void)type;
    if (void_input_debug_enabled()) void_log("[input] native key %u down=%u",vk,down);
    if (vk > 0 && vk < 256) void_input_key((uint32_t)vk, down);
}

JNIEXPORT void JNICALL Java_org_splitsecond_port_GameActivity_nativeText(JNIEnv *env, jclass type, jstring text)
{
    (void)type;
    if (!text) return;
    jsize length = (*env)->GetStringLength(env, text);
    if (length < 0 || length > 256) return;
    uint16_t units[256];
    (*env)->GetStringRegion(env, text, 0, length, (jchar *)units);
    if ((*env)->ExceptionCheck(env)) return;
    if (void_input_debug_enabled()) void_log("[input] native text units=%d first=%04X",length,length?units[0]:0);
    for (jsize i = 0; i < length; ++i) void_post_message(void_window_main(), 0x0102u, units[i], 1);
}

JNIEXPORT void JNICALL Java_org_splitsecond_port_GameActivity_nativeDelete(JNIEnv *env, jclass type)
{
    (void)env;
    (void)type;
    void_input_key(8, 1);
    void_input_key(8, 0);
}

JNIEXPORT void JNICALL Java_org_splitsecond_port_GameActivity_nativeButton(JNIEnv *env, jclass type, jboolean down)
{
    (void)env;
    (void)type;
    void_input_mouse_button(0, down);
}

JNIEXPORT void JNICALL Java_org_splitsecond_port_GameActivity_nativeRightButton(JNIEnv *env, jclass type, jboolean down)
{
    (void)env;
    (void)type;
    void_input_mouse_button(1, down);
}

JNIEXPORT void JNICALL Java_org_splitsecond_port_GameActivity_nativeMouseButton(JNIEnv *env, jclass type, jint button, jboolean down)
{
    (void)env; (void)type;
    if (button >= 0 && button < 5) void_input_mouse_button(button, down);
}

JNIEXPORT jboolean JNICALL Java_org_splitsecond_port_GameActivity_nativeProfileHit(JNIEnv *env, jclass type, jfloat x, jfloat y)
{
    (void)env; (void)type;
    if (!game_started || !isfinite(x) || !isfinite(y) || x < 0 || x > 1 || y < 0 || y > 1) return JNI_FALSE;
    void_machine_enter();
    uint32_t renderer = MEM32(0x870260u);
    float width = renderer && void_vm_readable(renderer + 0xE4, 4) ? 640 * MEMF(renderer + 0xE4) : 0;
    /* Include the name next to MainMenu.cpp's small avatar, with touch padding. */
    int hit = crashday_ui_scene(NULL) == 0 && isfinite(width) && width >= 640 &&
        x * width >= width - 200 && x * width <= width - 4 && y * 480 >= 12 && y * 480 <= 60;
    void_machine_leave();
    return hit ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jbyteArray JNICALL Java_org_splitsecond_port_GameActivity_nativePlayerNameGet(JNIEnv *env, jclass type)
{
    (void)type;
    extern void ss_player_name_copy(char *, size_t);
    char name[128];
    ss_player_name_copy(name, sizeof name);
    jsize length = (jsize)strlen(name);
    jbyteArray result = (*env)->NewByteArray(env, length);
    if (result) (*env)->SetByteArrayRegion(env, result, 0, length, (const jbyte *)name);
    return result;
}

JNIEXPORT void JNICALL Java_org_splitsecond_port_GameActivity_nativePlayerName(JNIEnv *env, jclass type, jbyteArray utf8)
{
    (void)type;
    if (!utf8) return;
    jsize length = (*env)->GetArrayLength(env, utf8);
    if (length < 0 || length > 63) return;
    char name[64] = {0};
    (*env)->GetByteArrayRegion(env, utf8, 0, length, (jbyte *)name);
    if ((*env)->ExceptionCheck(env)) return;
    for (jsize i = 0; i < length; ++i) if ((unsigned char)name[i] < 32 || name[i] == 127) return;
    extern void void_steam_player_name_set(const char *);
    void_steam_player_name_set(name);
}

JNIEXPORT void JNICALL Java_org_splitsecond_port_GameActivity_nativeWheel(JNIEnv *env, jclass type, jint delta)
{
    (void)env;
    (void)type;
    if (delta) void_input_mouse_wheel(delta);
}

JNIEXPORT void JNICALL Java_org_splitsecond_port_GameActivity_nativeCancelInput(JNIEnv *env, jclass type)
{
    (void)env;
    (void)type;
    void_input_cancel();
}

JNIEXPORT void JNICALL Java_org_splitsecond_port_GameActivity_nativeDrive(JNIEnv *env, jclass type,
    jfloat steer, jfloat throttle, jfloat brake)
{
    (void)env;
    (void)type;
    extern void void_input_drive(float, float, float);
    void_input_drive(steer, throttle, brake);
}

JNIEXPORT void JNICALL Java_org_splitsecond_port_GameActivity_nativeDriving(JNIEnv *env, jclass type, jboolean active)
{
    (void)env;
    (void)type;
    extern void void_input_drive_active(int);
    void_input_drive_active(active);
}

JNIEXPORT void JNICALL Java_org_splitsecond_port_GameActivity_nativeGamepad(JNIEnv *env, jclass type, jint mask, jboolean down)
{
    (void)env;
    (void)type;
    extern void void_input_pad_buttons(uint32_t, int);
    void_input_pad_buttons((uint32_t)mask, down);
}

JNIEXPORT void JNICALL Java_org_splitsecond_port_GameActivity_nativeController(JNIEnv *env, jclass type,
    jint buttons, jfloat left_x, jfloat left_y, jfloat right_x, jfloat right_y,
    jfloat left_trigger, jfloat right_trigger)
{
    (void)env;
    (void)type;
    extern void void_input_controller(uint32_t, float, float, float, float, float, float);
    void_input_controller((uint32_t)buttons, left_x, left_y, right_x, right_y, left_trigger, right_trigger);
}

JNIEXPORT void JNICALL Java_org_splitsecond_port_GameActivity_nativeHorizon(JNIEnv *env, jclass type, jfloat degrees)
{
    (void)env;
    (void)type;
    extern void void_input_horizon_set(float);
    void_input_horizon_set(degrees);
}

int void_android_touch_only(void) { return touch_only; }

JNIEXPORT void JNICALL Java_org_splitsecond_port_GameActivity_nativeTouchMode(JNIEnv *env, jclass type, jboolean touch)
{
    (void)env;
    (void)type;
    touch_only = touch != 0;
}

JNIEXPORT jboolean JNICALL Java_org_splitsecond_port_GameActivity_nativePointer(JNIEnv *env, jclass type,
    jfloat x, jfloat y, jboolean relative)
{
    (void)env;
    (void)type;
    if (!isfinite(x) || !isfinite(y) || fabsf(x) > 4 || fabsf(y) > 4) return JNI_FALSE;
    int w, h, sw, sh;
    void_input_screen_size(&w, &h);
    if (w <= 0 || h <= 0) return JNI_FALSE;
    if (relative) {
        float dx = x * w + pointer_remainder_x, dy = y * h + pointer_remainder_y;
        int ix = (int)dx, iy = (int)dy;
        pointer_remainder_x = dx - ix;
        pointer_remainder_y = dy - iy;
        void_input_mouse_move(ix, iy);
        return JNI_TRUE;
    }
    if (!void_android_display_size(&sw, &sh)) return JNI_FALSE;
    if (touch_only && game_started) {
        void_machine_enter();
        crashday_ui_snap_pointer(&x, &y);
        void_machine_leave();
    }
    float scale = fminf((float)sw / w, (float)sh / h);
    /* GLES uses integer blit bounds; Vulkan uses a floating viewport. */
    const char *renderer = getenv("CRASHDAY_RENDERER");
    int vk = renderer && !strcmp(renderer, "vulkan");
    float dw = vk ? w * scale : (int)(w * scale);
    float dh = vk ? h * scale : (int)(h * scale);
    float left = vk ? (sw - dw) * .5f : (int)(sw - dw) / 2;
    float top = vk ? (sh - dh) * .5f : sh - ((int)(sh - dh) / 2 + dh);
    if (dw <= 0 || dh <= 0) return JNI_FALSE;
    float px = (x * sw - left) * w / dw;
    float py = (y * sh - top) * h / dh;
    if (px < 0 || px >= w || py < 0 || py >= h) return JNI_FALSE;
    void_input_mouse_warp((int)px, (int)py);
    return JNI_TRUE;
}
#else
#include <stdint.h>
double crashday_world_aspect_numerator(void) { return .85; }
uint32_t crashday_steering_bits(uint32_t car, uint32_t previous) { (void)car; return previous; }
__attribute__((weak)) void void_android_request_refresh(uint32_t rate) { (void)rate; }
__attribute__((weak)) float crashday_hud_y(float y, float offset) { (void)offset; return y; }
__attribute__((weak)) float crashday_weapon_coord(unsigned weapon, unsigned axis, float value, float origin)
{ (void)weapon; (void)axis; (void)origin; return value; }
__attribute__((weak)) void crashday_cinematic_active(int active) { (void)active; }
__attribute__((weak)) int crash_test_requested;
__attribute__((weak)) void crashday_text_editor_at_cursor(void) {}
__attribute__((weak)) void crashday_race_menu_begin(uint32_t player) { (void)player; }
__attribute__((weak)) void crashday_race_menu_end(void) {}
__attribute__((weak)) void crashday_race_menu_button(void) {}
__attribute__((weak)) void crashday_ui_prepare(void) {}
__attribute__((weak)) void crashday_ui_layout_reset(void) {}
__attribute__((weak)) int crashday_ui_list_detached(uint32_t widget) { (void)widget; return 0; }
__attribute__((weak)) void crashday_ui_draw_begin(uint32_t widget) { (void)widget; }
__attribute__((weak)) void crashday_ui_draw_end(void) {}
__attribute__((weak)) float crashday_ui_text_begin(unsigned kind) { (void)kind; return 1; }
__attribute__((weak)) void crashday_ui_text_end(float scale) { (void)scale; }
#endif

#ifdef CRASHDAY_ANDROID_APP
JNIEXPORT void JNICALL Java_org_splitsecond_port_GameActivity_nativePictureOption(JNIEnv *env, jclass type, jint index, jint value)
{
    (void)env; (void)type;
    extern void ss_boa_set(unsigned, int);
    ss_boa_set((unsigned)index, value);
}
#endif
