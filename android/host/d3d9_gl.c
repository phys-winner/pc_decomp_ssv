/* copied from crashday/android/host/d3d9_gl.c 2026-12-05, adapted for split_second_pc */
/* The GL side of Direct3D 9: EGL, render targets, state, draws, blits, present. */
#define _GNU_SOURCE
#include "d3d9_internal.h"
#include "ss_online.h"
#include "ss_boa.h"
#include "d3d9_thread.inc"
#include "cdr_renderer.h"
#include "cdr_vk.h"
#include "cdr_shaderlib.h"
#include <time.h>
#include <EGL/egl.h>
#include <android/native_window.h>
#include <EGL/eglext.h>
#include <math.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <errno.h>
#include <ctype.h>
#include <unistd.h>
#define GL_CENSUS_OWNER
#include "d3d9_glcensus.inc"

static EGLDisplay egl_display = EGL_NO_DISPLAY;
static EGLContext egl_context = EGL_NO_CONTEXT;
static EGLSurface egl_surface = EGL_NO_SURFACE;
static int window_mode;
static int trace_textures, debug_noalpha, debug_nodepth, debug_nocull, trace_diff;
static int egl_swap_interval = 1;   /* the game's request: D3DPRESENT_INTERVAL_IMMEDIATE asks for 0 */
static int egl_swap_applied = -1;   /* the interval set on the current window surface; -1 = evaluate again */
static _Atomic float frame_limit = 60.0f;
/* Render-thread observations stay sticky across devices and context resets. */
static int gl_stencil_used;

static int gles_stencil_clear(void)
{
    static int enabled = -1;
    if (enabled < 0) {
        const char *gles_renderer = (const char *)glGetString(GL_RENDERER);
        /* No current context: leave the cached choice unresolved. */
        if (!gles_renderer) return 0;
        const char *value = getenv("CRASHDAY_GLES_STENCIL_CLEAR");
        enabled = 0;
        for (const char *p = gles_renderer; *p; ++p) {
            const char *q = p, *word = "adreno";
            while (*q && *word && tolower((unsigned char)*q) == *word) { ++q; ++word; }
            if (!*word) { enabled = 1; break; }
        }
        if (value && *value) enabled = strcmp(value, "0") != 0;
        char source[512];
        if (value && *value) snprintf(source, sizeof source, "env");
        else snprintf(source, sizeof source, "auto:%s", gles_renderer);
        const char *alpha_env = getenv("CRASHDAY_GLES_FF_ALPHA");
        void_log("[gl] H3: stencil_clear=%d (%s) ff_alpha=%d",
            enabled, source, !alpha_env || strcmp(alpha_env, "0") != 0);
    }
    return enabled;
}

static void note_gl_stencil_use(void)
{
    if (!gl_stencil_used) {
        gl_stencil_used = 1;
        void_log("[gl] stencil used by the game");
    }
}

extern uint32_t void_android_refresh_rate(int index) __attribute__((weak));

/* The renderer asks for OpenGL ES 3.2 and accepts 3.1 or 3.0. Three functions it uses are
 * newer than 3.0: indexed colour masks, base-vertex draws and border clamp. Below 3.2 they
 * come from the EXT/OES extension when the driver has it, otherwise from a portable form:
 * one mask for all targets, the base vertex folded into the attribute offsets, and
 * clamp-to-edge. The shipped GLSL is written to 3.00 rules and carries "#version 310 es",
 * which a 3.0 context receives as "#version 300 es" (FSR 1 needs textureGather and stays off).
 * <data>/gles-version caps the version for a check on a newer driver: 32, 31, 30, or 131 and
 * 130 to also ignore the extensions. */
typedef void (GL_APIENTRY *gl_color_maski_fn)(GLuint, GLboolean, GLboolean, GLboolean, GLboolean);
typedef void (GL_APIENTRY *gl_draw_bv_fn)(GLenum, GLsizei, GLenum, const void *, GLint);
typedef void (GL_APIENTRY *gl_draw_range_bv_fn)(GLenum, GLuint, GLuint, GLsizei, GLenum, const void *, GLint);
typedef void (GL_APIENTRY *gl_draw_instanced_bv_fn)(GLenum, GLsizei, GLenum, const void *, GLsizei, GLint);
static PFNGLFRAMEBUFFERTEXTURE2DMULTISAMPLEEXTPROC msrtt_texture;
static PFNGLRENDERBUFFERSTORAGEMULTISAMPLEEXTPROC msrtt_storage;
static GLint msrtt_max_samples;
static int msaa_path_logged;

void d3d_gl_msaa_log(const d3d_surface *s)
{
    if (!s->multisample || s->fmt->depth || msaa_path_logged) return;
    msaa_path_logged = 1;
    if (s->msrtt) void_log("[gl] MSAA: render-to-texture (EXT_multisampled_render_to_texture, %u samples)", s->multisample);
    else void_log("[gl] MSAA: resolve path (%u samples, EXT unavailable, disabled, or target requires stored samples)", s->multisample);
}

static int gles_minor = 2;
static gl_color_maski_fn color_maski_fn;
static gl_draw_bv_fn draw_bv_fn;
static gl_draw_range_bv_fn draw_range_bv_fn;
static gl_draw_instanced_bv_fn draw_instanced_bv_fn;
static int base_vertex_native = 1, border_clamp_native = 1;
static PFNGLTEXTUREVIEWOESPROC srgb_texture_view;
static int srgb_write_control;
static int srgb_override, srgb_decode, srgb_s3tc;

/* Process-wide choice, like the other userdata renderer markers. */
static int gles_srgb_legacy(void)
{
    static int legacy = -1;
    if (legacy < 0) {
        char path[1024];
        snprintf(path, sizeof path, "%s/gles-srgb-legacy", void_data_dir());
        legacy = access(path, F_OK) == 0;
    }
    return legacy;
}

static int srgb_unorm_rgb(uint32_t format)
{
    return format == 21 || format == 22 || format == 32 || format == 33;
}

static int srgb_read_format(uint32_t format)
{
    return srgb_unorm_rgb(format) ||
        (format >= 0x31545844u && format <= 0x35545844u && (format & 0x00ffffffu) == 0x00545844u);
}

int d3d_gl_gles_minor(void) { return gles_minor; }

static int has_extension(const char *extensions, const char *name)
{
    size_t length = strlen(name);
    for (const char *at = extensions; at && (at = strstr(at, name)) != NULL; at += length)
        if ((at == extensions || at[-1] == ' ') && (at[length] == ' ' || !at[length])) return 1;
    return 0;
}

static unsigned s3tc_formats(const char *extensions, const GLint *formats, GLint count)
{
    unsigned advertised = 0, listed = 0;
    if (has_extension(extensions, "GL_EXT_texture_compression_s3tc")) {
        advertised = S3TC_DXT1_RGB | S3TC_DXT1_RGBA | S3TC_DXT3 | S3TC_DXT5;
    } else {
        if (has_extension(extensions, "GL_EXT_texture_compression_dxt1") ||
            has_extension(extensions, "GL_ANGLE_texture_compression_dxt1"))
            advertised |= S3TC_DXT1_RGB | S3TC_DXT1_RGBA;
        if (has_extension(extensions, "GL_ANGLE_texture_compression_dxt3")) advertised |= S3TC_DXT3;
        if (has_extension(extensions, "GL_ANGLE_texture_compression_dxt5")) advertised |= S3TC_DXT5;
    }
    for (GLint i = 0; i < count; ++i)
        if (formats[i] >= 0x83f0 && formats[i] <= 0x83f3) listed |= 1u << (2 * (formats[i] - 0x83f0));
    return advertised & listed;
}

/* The DXT formats that are stored as ASTC (d3d9_astc.inc): those the GPU can neither sample nor, for the ones with
 * alpha blocks, take as ATC, which keeps the alpha blocks as they are. */
static unsigned atc_listed;
static void find_astc_for_dxt(void)
{
    static const uint8_t block[16] = { 0xFC, 0xFD, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0, 0, 0, 0, 0xFF, 0xFF, 0xFF, 0xFF };
    const char *flag = getenv("SS_GLES_ASTC");
    unsigned s3tc = d3d_gl_limits.s3tc_formats, wanted = 0;
    d3d_gl_limits.astc_dxt = 0;
    if (!d3d_gl_limits.astc_ldr || (flag && *flag == '0')) {
        void_log("[texture] DXT as ASTC: off (%s)", d3d_gl_limits.astc_ldr ? "gles-astc = 0" : "the GPU has no ASTC");
        return;
    }
    if (!(s3tc & S3TC_DXT1_RGBA)) wanted |= 1u << 1;
    if (!(s3tc & S3TC_DXT3) && atc_listed != 3) wanted |= 1u << 3;
    if (!(s3tc & S3TC_DXT5) && atc_listed != 3) wanted |= 1u << 5;
    if (wanted) {
        GLuint texture = 0;
        while (glGetError() != GL_NO_ERROR) {}
        glGenTextures(1, &texture);
        glBindTexture(GL_TEXTURE_2D, texture);
        glTexStorage2D(GL_TEXTURE_2D, 1, GL_COMPRESSED_RGBA_ASTC_4x4_KHR, 4, 4);
        glCompressedTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 4, 4, GL_COMPRESSED_RGBA_ASTC_4x4_KHR, 16, block);
        GLenum error = glGetError();
        glBindTexture(GL_TEXTURE_2D, 0);
        glDeleteTextures(1, &texture);
        if (error) { void_log("[texture] DXT as ASTC: off (upload probe: GL error %04X)", error); return; }
    }
    d3d_gl_limits.astc_dxt = wanted;
    void_log("[texture] DXT as ASTC: DXT1=%d DXT3=%d DXT5=%d", wanted >> 1 & 1, wanted >> 3 & 1, wanted >> 5 & 1);
}

static void find_s3tc_formats(const char *extensions)
{
    GLint count = 0;
    glGetIntegerv(GL_NUM_COMPRESSED_TEXTURE_FORMATS, &count);
    d3d_gl_limits.s3tc_formats = 0;
    atc_listed = 0;
    if (count > 0 && count <= 4096) {
        GLint *formats = (GLint *)malloc((size_t)count * sizeof *formats);
        if (formats) {
            glGetIntegerv(GL_COMPRESSED_TEXTURE_FORMATS, formats);
            if (!glGetError()) d3d_gl_limits.s3tc_formats = s3tc_formats(extensions, formats, count);
            for (GLint i = 0; i < count; ++i) atc_listed |= formats[i] == 0x8C93 ? 1u : formats[i] == 0x87EE ? 2u : 0;
            free(formats);
        }
    }
    d3d_gl_limits.s3tc_full = has_extension(extensions, "GL_EXT_texture_compression_s3tc");
    unsigned mask = d3d_gl_limits.s3tc_formats;
    void_log("[texture] GLES S3TC: DXT1 RGB=%d RGBA=%d DXT3=%d DXT5=%d",
             !!(mask & S3TC_DXT1_RGB), !!(mask & S3TC_DXT1_RGBA), !!(mask & S3TC_DXT3), !!(mask & S3TC_DXT5));
}

static void gles_level_init(const char *extensions, int cap, int ignore_extensions)
{
    GLint major = 0, minor = 0;
    glGetIntegerv(GL_MAJOR_VERSION, &major);
    glGetIntegerv(GL_MINOR_VERSION, &minor);
    gles_minor = major > 3 ? 2 : minor > 2 ? 2 : minor;
    if (cap < gles_minor) gles_minor = cap;
    if (gles_minor >= 2) {
        color_maski_fn = glColorMaski;
        draw_bv_fn = glDrawElementsBaseVertex;
        draw_range_bv_fn = glDrawRangeElementsBaseVertex;
        draw_instanced_bv_fn = glDrawElementsInstancedBaseVertex;
        base_vertex_native = border_clamp_native = 1;
        return;
    }
    static const char *const suffix[] = { "EXT", "OES" };
    const char *known = ignore_extensions ? "" : extensions ? extensions : "";
    color_maski_fn = NULL;
    draw_bv_fn = NULL; draw_range_bv_fn = NULL; draw_instanced_bv_fn = NULL;
    for (int i = 0; i < 2 && !color_maski_fn; ++i) {
        char name[64];
        snprintf(name, sizeof name, "GL_%s_draw_buffers_indexed", suffix[i]);
        if (!has_extension(known, name)) continue;
        snprintf(name, sizeof name, "glColorMaski%s", suffix[i]);
        color_maski_fn = (gl_color_maski_fn)eglGetProcAddress(name);
    }
    for (int i = 0; i < 2 && !draw_bv_fn; ++i) {
        char name[64];
        snprintf(name, sizeof name, "GL_%s_draw_elements_base_vertex", suffix[i]);
        if (!has_extension(known, name)) continue;
        snprintf(name, sizeof name, "glDrawElementsBaseVertex%s", suffix[i]);
        gl_draw_bv_fn draw = (gl_draw_bv_fn)eglGetProcAddress(name);
        snprintf(name, sizeof name, "glDrawRangeElementsBaseVertex%s", suffix[i]);
        gl_draw_range_bv_fn range = (gl_draw_range_bv_fn)eglGetProcAddress(name);
        snprintf(name, sizeof name, "glDrawElementsInstancedBaseVertex%s", suffix[i]);
        gl_draw_instanced_bv_fn instanced = (gl_draw_instanced_bv_fn)eglGetProcAddress(name);
        if (draw && range && instanced) { draw_bv_fn = draw; draw_range_bv_fn = range; draw_instanced_bv_fn = instanced; }
    }
    base_vertex_native = draw_bv_fn != NULL;
    /* The three border-clamp extensions share the enumerant values. */
    border_clamp_native = has_extension(known, "GL_EXT_texture_border_clamp") ||
        has_extension(known, "GL_OES_texture_border_clamp") || has_extension(known, "GL_NV_texture_border_clamp");
    void_log("[gl] OpenGL ES 3.%d path: colour masks %s, base vertex %s, border clamp %s", gles_minor,
        color_maski_fn ? "indexed" : "shared", base_vertex_native ? "extension" : "attribute offsets",
        border_clamp_native ? "extension" : "clamp to edge");
}

/* "#version 310 es" becomes "#version 300 es" on an OpenGL ES 3.0 context. */
void d3d_gl_shader_source(GLuint shader, const char *source)
{
    if (gles_minor >= 1 || strncmp(source, "#version 310 es", 15)) { glShaderSource(shader, 1, &source, NULL); return; }
    char *copy = strdup(source);
    if (!copy) { glShaderSource(shader, 1, &source, NULL); return; }
    copy[10] = '0';
    const char *text = copy;
    glShaderSource(shader, 1, &text, NULL);
    free(copy);
}

/* Android composites one buffer per display refresh. With swap interval 0 the
 * BufferQueue is asynchronous: a buffer queued while the previous one still
 * waits replaces it. The port's limiter does not run on the panel's clock (the
 * Huawei POT-LX1 reports 60 Hz and refreshes at 59.96 Hz), so every 25 s the
 * two cadences meet and render-thread jitter discards finished frames in
 * bursts: 44-56 FPS reached the screen while the game made 60. Interval 0
 * gains no latency when the limiter paces at or below the display rate, so
 * FIFO then keeps every frame; an uncapped or faster-than-display limit keeps
 * the game's choice. */
static uint32_t display_refresh(void)
{
    return void_android_refresh_rate ? void_android_refresh_rate(-1) : 0;
}

static int limiter_paces_display(float fps, uint32_t refresh)
{
    return fps > 0.0f && refresh > 0 && fps <= (float)refresh + 0.5f;
}

/* A limit at the display's nominal rate paces 0.1% slower than it. Panels run
 * a little off their nominal rate; a producer faster than the panel keeps the
 * FIFO queue full and the game waiting on the swap (extra input latency),
 * while a slightly slower one repeats a single frame about once a minute. */
static double limiter_period_seconds(float fps, uint32_t refresh)
{
    double seconds = 1.0 / (double)fps;
    if (limiter_paces_display(fps, refresh) && fps >= (float)refresh - 0.5f) seconds *= 1.001;
    return seconds;
}

static float effective_frame_limit(void)
{
    float configured = atomic_load(&frame_limit);
    return configured > 60.0f ? (float)port_fps_effective() : configured;
}

static int effective_swap_interval(void)
{
    if (effective_frame_limit() == 60.0f) {
        uint32_t refresh = display_refresh();
        double ratio = (double)refresh / 60.0;
        int multiple = (int)lround(ratio);
        if (multiple >= 1 && fabs(ratio - multiple) <= 0.03 * multiple) return multiple;
        return 1;
    }
    return egl_swap_interval || limiter_paces_display(effective_frame_limit(), display_refresh()) ? 1 : 0;
}

/* A limit that is an exact fraction of the display rate (60 FPS on a 120 Hz
 * panel) still shows frames 8.3/16.7/25 ms apart when each is presented at
 * the first refresh after it is ready: render-thread jitter decides which
 * side of a refresh a frame lands on (POCO X3, 13% of frames at 25 ms). Each
 * frame then gets a presentation time on a steady 1/limit cadence, so
 * SurfaceFlinger shows it every k-th refresh. Returns k, or 0 when the rates
 * are not such a fraction (60 on 90 Hz) or the limiter matches the display. */
static unsigned presentation_cadence(float fps, uint32_t refresh)
{
    if (!(fps > 0.0f) || !refresh) return 0;
    double ratio = (double)refresh / (double)fps;
    unsigned k = (unsigned)lround(ratio);
    return k >= 2 && k <= 8 && fabs(ratio - k) < 0.005 * k ? k : 0;
}

typedef EGLBoolean (*presentation_time_fn)(EGLDisplay, EGLSurface, EGLnsecsANDROID);
static presentation_time_fn egl_presentation_time;
static int egl_presentation_checked;
static uint64_t present_target_ns;   /* the last frame's requested presentation time; 0 = start over */

/* Restrict the experiment to the 30 FPS / 120 Hz four-refresh cadence. */
static uint64_t pace_slack_ns(float fps, uint32_t refresh)
{
    const char *s = getenv("SS_PACE_SLACK");
    if (fps != 30.0f || presentation_cadence(fps, refresh) != 4 || !s || !*s) return 0;
    char *end;
    unsigned long us = strtoul(s, &end, 10);
    if (*end || end == s || us > 8000 || *s == '-') return 0;
    return (uint64_t)us * 1000;
}

static void schedule_presentation(int swap)
{
    if (!egl_presentation_checked) {
        egl_presentation_checked = 1;
        const char *extensions = eglQueryString(egl_display, EGL_EXTENSIONS);
        if (extensions && strstr(extensions, "EGL_ANDROID_presentation_time"))
            egl_presentation_time = (presentation_time_fn)eglGetProcAddress("eglPresentationTimeANDROID");
    }
    float fps = effective_frame_limit();
    uint32_t refresh = display_refresh();
    /* On a fixed 120 Hz screen a 90 FPS stream spans four refreshes every
     * three pictures. Give the compositor regular 11.11 ms timestamps
     * instead of rounding the stream to an integer refresh interval. */
    unsigned k = presentation_cadence(fps, refresh);
    if (!egl_presentation_time || swap != 1 || (!k && !(fps > 60 && refresh > fps))) {
        present_target_ns = 0;
        return;
    }
    uint64_t period = (uint64_t)(1e9 / (double)fps), now = void_perf_now_ns();
    uint64_t target = present_target_ns + period;
    /* Start over after a stall, a resume or a cadence change: one period ahead
     * leaves the GPU a frame of time, and the cadence then keeps its phase. */
    if (!present_target_ns || target < now + period / 4 || target > now + 3 * period) {
        if (!present_target_ns)
            void_log("[gl] presentation times %.3f ms (%.0f FPS on %u Hz)", (double)period / 1e6, fps, refresh);
        target = now + period;
    }
    if (egl_presentation_time(egl_display, egl_surface, (EGLnsecsANDROID)target)) present_target_ns = target;
    else present_target_ns = 0;
}
static int dump_every;
d3d_gl_limits_t d3d_gl_limits;
static float max_anisotropy = 1.0f;
float d3d_gl_max_anisotropy(void) { return max_anisotropy; }

static void find_anisotropy(void)
{
    GLint count = 0;
    glGetIntegerv(GL_NUM_EXTENSIONS, &count);
    max_anisotropy = 1.0f;
    for (GLint i = 0; i < count; ++i) {
        const char *extension = (const char *)glGetStringi(GL_EXTENSIONS, (GLuint)i);
        if (extension && !strcmp(extension, "GL_EXT_texture_filter_anisotropic")) {
            GLfloat limit = 1.0f;
            glGetFloatv(GL_MAX_TEXTURE_MAX_ANISOTROPY_EXT, &limit);
            if (isfinite(limit) && limit >= 1.0f) max_anisotropy = limit;
            break;
        }
    }
}
static uint32_t trace_frame;   /* defined with the tracing helpers */
static GLuint vao;
static GLuint upload_unit = 31;   /* texture uploads bind here, away from the sampler units */
#define FB_UNKNOWN 0xFFFFFFFFu
/* Binding caches (see bind_texture and d3d_gl_bind_targets). */
static GLuint unit_tex[32], unit_sampler[32];
static GLuint unit_storage[32];
static GLenum unit_target[32];
static int active_unit = -1;
static uint64_t draw_calls;   /* for the per-frame statistics */
static uint64_t depth_discards;   /* presents that invalidated the automatic depth-stencil */
static uint64_t vb_upload_calls, vb_upload_bytes, vb_upload_frame_bytes, vb_upload_peak_bytes, vb_sparse_calls, vb_sparse_saved;
typedef struct { GLuint buffer; GLint size; GLenum type; GLboolean norm; GLsizei stride; uintptr_t offset; GLuint divisor; } attr_state;
static attr_state attr_cache[16];
static GLuint elem_buffer = FB_UNKNOWN;
static int attr_cache_ready;
static int raster_state_valid;
#define GL_LEAN_OWNER
#include "d3d9_gllean.inc"
static uint64_t frame_deadline_ns, frame_period_ns;       /* the game's thread: frame limiter */
/* Render thread -> game: a window surface to present into; the limiter starts over. */
static _Atomic int surface_live, pace_restart;
void d3d_rt_settle(void);
void d3d_rt_mirror_frame(uint32_t frame);
extern uint32_t d3d_constant_generation;

/* Hidden 60 FPS gate; CPU samples do not depend on GPU timer support. */
static int fps_gate_checked, fps_gate_enabled;
static uint64_t gate_gpu_ns;
static unsigned gate_gpu_samples;
static int fps_gate(void)
{
    if (!fps_gate_checked) {
        const char *value = getenv("SS_FPS_GATE");
        fps_gate_enabled = value && !strcmp(value, "1");
        fps_gate_checked = 1;
    }
    return fps_gate_enabled;
}

static int gate_compare(const void *a, const void *b)
{
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}

static int gate_gpu_busy(void)
{
    static const char *const paths[] = {
        "/sys/class/kgsl/kgsl-3d0/gpu_busy_percentage",
        "/sys/devices/platform/18500000.mali/gpu_busy"
    };
    for (unsigned i = 0; i < sizeof paths / sizeof paths[0]; ++i) {
        FILE *f = fopen(paths[i], "r");
        if (!f) continue;
        int value = -1;
        int ok = fscanf(f, "%d", &value) == 1;
        fclose(f);
        if (ok && value >= 0 && value <= 100) return value;
    }
    return -1;
}

static void gate_cpu_frame(uint64_t work_ns, uint64_t main_ns, uint64_t render_ns)
{
    enum { SAMPLES = 240 };
    static uint64_t start, work_samples[SAMPLES], main_samples[SAMPLES], render_samples[SAMPLES];
    static unsigned count;
    uint64_t now = void_perf_now_ns();
    if (!fps_gate() || port_fps_target() != 60) { start = 0; count = 0; return; }
    if (!start) start = now;
    if (count < SAMPLES && work_ns) { work_samples[count] = work_ns; main_samples[count] = main_ns; render_samples[count++] = render_ns; }
    if (now - start < 1000000000ull || !count) return;
    qsort(work_samples, count, sizeof *work_samples, gate_compare);
    qsort(main_samples, count, sizeof *main_samples, gate_compare);
    qsort(render_samples, count, sizeof *render_samples, gate_compare);
    unsigned p95 = (count * 95 + 99) / 100 - 1;
    int busy = gate_gpu_busy();
    void_log("[fps-gate] limit=60 threaded=%d samples=%u main_ms median=%.3f p95=%.3f main_cpu_ms median=%.3f p95=%.3f render_ms median=%.3f p95=%.3f gpu_busy_pct=%d gpu_span_ms=%.3f gpu_samples=%u",
             d3d_rt_threaded(), count, (work_samples[(count - 1) / 2] + work_samples[count / 2]) / 2e6, work_samples[p95] / 1e6,
             (main_samples[(count - 1) / 2] + main_samples[count / 2]) / 2e6, main_samples[p95] / 1e6,
             (render_samples[(count - 1) / 2] + render_samples[count / 2]) / 2e6, render_samples[p95] / 1e6,
             busy, gate_gpu_samples ? gate_gpu_ns / 1e6 / gate_gpu_samples : -1.0, gate_gpu_samples);
    start = now; count = 0; gate_gpu_ns = 0; gate_gpu_samples = 0;
}

/* Opt-in GPU render-span measurements; availability polling never stalls the pipeline. */
#define GPU_PROFILE_QUERIES 8
static PFNGLBEGINQUERYEXTPROC gpu_begin_query;
static PFNGLENDQUERYEXTPROC gpu_end_query;
static PFNGLGETQUERYOBJECTUI64VEXTPROC gpu_query_result;
static GLuint gpu_queries[GPU_PROFILE_QUERIES];
static GLsync gpu_fences[GPU_PROFILE_QUERIES];
static uint32_t gpu_frames[GPU_PROFILE_QUERIES];
static uint64_t gpu_started_ns[GPU_PROFILE_QUERIES];
static unsigned char gpu_pending[GPU_PROFILE_QUERIES], gpu_valid[GPU_PROFILE_QUERIES];
static int gpu_active = -1, gpu_attempted;

static void gpu_profile_init(const char *extensions)
{
    char path[1100];
    /* The explicit flag is sufficient opt-in, including the launcher's normal
     * userdata folder; profiling must not require moving the player's saves. */
    snprintf(path, sizeof path, "%s/gpu-profile", void_data_dir());
    FILE *flag = fopen(path, "rb");
    if (!flag && !fps_gate()) return;
    if (flag) fclose(flag);
    if (!extensions || !strstr(extensions, "GL_EXT_disjoint_timer_query")) {
        void_log("[gpu] EXT_disjoint_timer_query unavailable");
        return;
    }
    gpu_begin_query = (PFNGLBEGINQUERYEXTPROC)eglGetProcAddress("glBeginQueryEXT");
    gpu_end_query = (PFNGLENDQUERYEXTPROC)eglGetProcAddress("glEndQueryEXT");
    gpu_query_result = (PFNGLGETQUERYOBJECTUI64VEXTPROC)eglGetProcAddress("glGetQueryObjectui64vEXT");
    if (!gpu_begin_query || !gpu_end_query || !gpu_query_result) { gpu_begin_query = NULL; return; }
    GLint bits = 0, disjoint = 0;
    glGetQueryiv(GL_TIME_ELAPSED_EXT, GL_QUERY_COUNTER_BITS_EXT, &bits);
    if (!bits) { gpu_begin_query = NULL; void_log("[gpu] elapsed counter has no useful bits"); return; }
    glGetIntegerv(GL_GPU_DISJOINT_EXT, &disjoint);
    glGenQueries(GPU_PROFILE_QUERIES, gpu_queries);
    void_log("[gpu] asynchronous render spans enabled (%d counter bits); spans can include GPU starvation by CPU submission", bits);
    void_log("[frame] columns: frame mono_ns game_cpu_ns game_wait_ns render_cpu_ns");
}

static void gpu_profile_begin(uint32_t frame)
{
    if (!gpu_begin_query || gpu_attempted) return;
    gpu_attempted = 1;
    for (unsigned i = 0; i < GPU_PROFILE_QUERIES; ++i) if (!gpu_pending[i]) {
        gpu_active = (int)i;
        gpu_frames[i] = frame;
        gpu_started_ns[i] = void_perf_now_ns();
        gpu_begin_query(GL_TIME_ELAPSED_EXT, gpu_queries[i]);
        break;
    }
}

static void gpu_profile_end(uint32_t frame)
{
    if (!gpu_begin_query) return;
    if (gpu_active >= 0) {
        gpu_end_query(GL_TIME_ELAPSED_EXT);
        gpu_pending[gpu_active] = gpu_valid[gpu_active] = 1;
        gpu_fences[gpu_active] = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
        if (!gpu_fences[gpu_active]) {
            gpu_pending[gpu_active] = 0;
            gpu_begin_query = NULL;
            gpu_active = -1;
            void_log("[gpu] cannot fence query completion; profiling disabled");
            return;
        }
        gpu_active = -1;
    }
    GLint disjoint = 0;
    glGetIntegerv(GL_GPU_DISJOINT_EXT, &disjoint);
    if (disjoint) {
        memset(gpu_valid, 0, sizeof gpu_valid);
        void_log("[gpu] disjoint at frame %u; pending timings discarded", frame);
    }
    for (unsigned i = 0; i < GPU_PROFILE_QUERIES; ++i) if (gpu_pending[i]) {
        /* A signalled fence makes the result ready without the older Mali availability-query path. */
        GLenum done = glClientWaitSync(gpu_fences[i], 0, 0);
        if (done != GL_ALREADY_SIGNALED && done != GL_CONDITION_SATISFIED) continue;
        if (gpu_valid[i]) {
            GLuint64 elapsed = 0;
            gpu_query_result(gpu_queries[i], GL_QUERY_RESULT, &elapsed);
            if (elapsed <= void_perf_now_ns() - gpu_started_ns[i]) {
                if (fps_gate()) { gate_gpu_ns += elapsed; ++gate_gpu_samples; }
                else void_log("[gpu] frame %u render_ns %llu", gpu_frames[i], (unsigned long long)elapsed);
            }
            else void_log("[gpu] frame %u invalid timer elapsed_ns %llu exceeds host_ns %llu", gpu_frames[i],
                (unsigned long long)elapsed, (unsigned long long)(void_perf_now_ns() - gpu_started_ns[i]));
        }
        glDeleteSync(gpu_fences[i]);
        gpu_fences[i] = NULL;
        gpu_pending[i] = 0;
    }
    gpu_attempted = 0;
}

/* The Android activity provides the window; the shell build has none. */
__attribute__((weak)) void *void_android_window(void) { return NULL; }
__attribute__((weak)) void void_android_frame_presented(void) {}
__attribute__((weak)) void void_android_gpu_strings(const char *name, const char *driver) { (void)name; (void)driver; }
__attribute__((weak)) void *void_android_window_current(uint32_t *serial, int wait) { (void)wait; *serial = 0; return NULL; }
__attribute__((weak)) void *void_android_window_acquire(uint32_t *serial, int wait) { return void_android_window_current(serial, wait); }
__attribute__((weak)) void void_android_window_release(void *window) { (void)window; }
__attribute__((weak)) void void_android_window_ack(uint32_t serial) { (void)serial; }
extern int void_net_session_active(void);

/* The window surface follows the activity's (android_main.c): the context
 * stays current on a 1x1 pbuffer while there is none. */
static EGLConfig egl_config;
static EGLSurface egl_pbuffer = EGL_NO_SURFACE;
static uint32_t egl_window_serial;

/* The window buffer has the size of the game's picture and the system scales it, which it can do while it composes.
 * On a slow GPU the full-size copy costs more than one millisecond per frame. gles-window: 1 = always, 0 = never,
 * default = on devices that also get the small picture (display.c). */
static int gles_window = -1;
static void size_window_buffer(void *window)
{
    ANativeWindow *w = (ANativeWindow *)window;
    const char *text = getenv("SS_GLES_WINDOW"), *vw = getenv("CRASHDAY_RENDER_WIDTH"), *vh = getenv("CRASHDAY_RENDER_HEIGHT");
    int pw = vw ? atoi(vw) : 0, ph = vh ? atoi(vh) : 0;
    if (gles_window < 0) gles_window = text && *text ? atoi(text) != 0 : ph > 0 && ph <= 600;
    ANativeWindow_setBuffersGeometry(w, 0, 0, 0);
    int width = ANativeWindow_getWidth(w), height = ANativeWindow_getHeight(w);
    if (pw <= 0 || ph <= 0 || width <= 0 || height <= 0 || !gles_window) return;
    float scale = fminf((float)width / (float)pw, (float)height / (float)ph);
    if (scale < 1.25f) return;
    int bw = (int)lroundf((float)width / scale), bh = (int)lroundf((float)height / scale);
    int error = ANativeWindow_setBuffersGeometry(w, bw, bh, 0);
    void_log("[gl] window buffer %dx%d for a %dx%d window (%d)", bw, bh, width, height, error);
}

/* Take up the activity's current window if it changed since the last frame.
 * Without one (the app in the background) the game waits here, letting the
 * other guest threads run, until the activity has a surface again. A session
 * with other players goes on, drawing into the pbuffer. */
static void follow_window(void)
{
    uint32_t serial;
    void *window = void_android_window_acquire(&serial, 0);
    if (serial == egl_window_serial && (window || void_net_session_active() || ss_online_active())) { void_android_window_release(window); return; }
    atomic_store(&pace_restart, 1);
    raster_state_valid = 0;
    lean_forget();
    eglMakeCurrent(egl_display, egl_pbuffer, egl_pbuffer, egl_context);
    if (egl_surface != EGL_NO_SURFACE) eglDestroySurface(egl_display, egl_surface);
    egl_surface = EGL_NO_SURFACE;
    atomic_store(&surface_live, 0);
    egl_window_serial = serial;
    void_android_window_ack(serial);
    if (!window) {
        if (void_net_session_active() || ss_online_active()) {
            void_log("[gl] surface gone: the session with the other players goes on without it");
            return;
        }
        void_log("[gl] surface gone: the game waits for the activity");
        d3d_rt_wait_begin();
        window = void_android_window_acquire(&serial, 1);
        d3d_rt_wait_end();
        egl_window_serial = serial;
    }
    size_window_buffer(window);
    egl_surface = eglCreateWindowSurface(egl_display, egl_config, (EGLNativeWindowType)window, NULL);
    void_android_window_release(window);
    if (egl_surface == EGL_NO_SURFACE || !eglMakeCurrent(egl_display, egl_surface, egl_surface, egl_context)) {
        void_log("[gl] new window surface failed %04X", eglGetError());
        eglMakeCurrent(egl_display, egl_pbuffer, egl_pbuffer, egl_context);
        egl_surface = EGL_NO_SURFACE;
    } else {
        eglSwapInterval(egl_display, egl_swap_interval);
        egl_swap_applied = -1;   /* the next present applies the effective interval */
        present_target_ns = 0;   /* and starts a new presentation cadence */
        atomic_store(&surface_live, 1);
        void_log("[gl] presenting into a new window surface");
    }
    void_android_window_ack(serial);
}

static void find_multisample_modes(void);
static void d3d_msaa_prefill(void);

static void effect_neutral_init(void);

static int gl_init(void)
{
    if (cdr_renderer_is_vulkan()) {
        if (!cdr_vk_init()) return 0;
        d3d_gl_limits.max_texture = 8192;
        d3d_gl_limits.max_3d_texture = 2048;
        d3d_gl_limits.max_draw_buffers = 4;
        d3d_gl_limits.astc_ldr = 1;
        max_anisotropy = 16.0f;
        d3d_msaa_prefill();
        d3d_pace_arm(0);
        return 1;
    }
    raster_state_valid = 0;
    lean_init();
    if (egl_context != EGL_NO_CONTEXT) {
        if (!vao) { glGenVertexArrays(1, &vao); glBindVertexArray(vao); }
        effect_neutral_init();
        return 1;
    }
    egl_display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (!eglInitialize(egl_display, NULL, NULL)) {
        EGLint error = eglGetError();
        void_log("[gl] eglInitialize failed %04X", error);
        cdr_start_error("eglInitialize: EGL error %04X", (unsigned)error);
        return 0;
    }
    void *window = void_android_window_acquire(&egl_window_serial, 0);
    void_log("[gl] initial native window=%p serial=%u", window, egl_window_serial);
    if (!window) window = void_android_window_acquire(&egl_window_serial, 1);   /* NULL in the shell build */
    window_mode = window != NULL;
    const EGLint attrs[] = {
        EGL_SURFACE_TYPE, window_mode ? EGL_WINDOW_BIT | EGL_PBUFFER_BIT : EGL_PBUFFER_BIT,
        EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT_KHR,
        EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
        EGL_DEPTH_SIZE, 0, EGL_STENCIL_SIZE, 0, EGL_NONE };
    EGLConfig config;
    EGLint n = 0;
    if (!eglChooseConfig(egl_display, attrs, &config, 1, &n) || !n) {
        void_android_window_release(window); void_log("[gl] no EGL config");
        cdr_start_error("eglChooseConfig: no OpenGL ES 3 RGBA8888 configuration");
        return 0;
    }
    egl_config = config;
    const char *level = getenv("CRASHDAY_GLES_VERSION");
    int level_value = level ? atoi(level) : 32;
    int ignore_extensions = level_value >= 100;
    int level_cap = level_value % 100 == 30 ? 0 : level_value % 100 == 31 ? 1 : 2;
    egl_context = EGL_NO_CONTEXT;
    for (int minor = level_cap; minor >= 0 && egl_context == EGL_NO_CONTEXT; --minor) {
        const EGLint ctx_attrs[] = { EGL_CONTEXT_CLIENT_VERSION, 3, EGL_CONTEXT_MINOR_VERSION_KHR, minor, EGL_NONE };
        egl_context = eglCreateContext(egl_display, config, EGL_NO_CONTEXT, ctx_attrs);
        if (egl_context == EGL_NO_CONTEXT) void_log("[gl] no OpenGL ES 3.%d context (%04X)", minor, eglGetError());
    }
    if (egl_context == EGL_NO_CONTEXT) {
        EGLint error = eglGetError();
        void_android_window_release(window); void_log("[gl] eglCreateContext failed %04X", error);
        cdr_start_error("eglCreateContext: no OpenGL ES 3.x context (EGL error %04X)", (unsigned)error);
        return 0;
    }
    const EGLint pb[] = { EGL_WIDTH, 16, EGL_HEIGHT, 16, EGL_NONE };
    if (window_mode) {
        size_window_buffer(window);
        egl_surface = eglCreateWindowSurface(egl_display, config, (EGLNativeWindowType)window, NULL);
        void_android_window_release(window);
        egl_pbuffer = eglCreatePbufferSurface(egl_display, config, pb);
    } else {
        egl_surface = eglCreatePbufferSurface(egl_display, config, pb);
    }
    if (egl_surface == EGL_NO_SURFACE || (window_mode && egl_pbuffer == EGL_NO_SURFACE) ||
        !eglMakeCurrent(egl_display, egl_surface, egl_surface, egl_context)) {
        EGLint error = eglGetError();
        void_log("[gl] EGL surface/current failed %04X", error);
        cdr_start_error("eglCreateWindowSurface/eglMakeCurrent: EGL error %04X", (unsigned)error);
        if (egl_surface != EGL_NO_SURFACE) eglDestroySurface(egl_display, egl_surface);
        if (egl_pbuffer != EGL_NO_SURFACE) eglDestroySurface(egl_display, egl_pbuffer);
        eglDestroyContext(egl_display, egl_context);
        eglTerminate(egl_display);
        egl_surface = egl_pbuffer = EGL_NO_SURFACE;
        egl_context = EGL_NO_CONTEXT;
        egl_display = EGL_NO_DISPLAY;
        return 0;
    }
    if (window_mode) eglSwapInterval(egl_display, egl_swap_interval);
    atomic_store(&surface_live, window_mode);
    const char *gles_renderer = (const char *)glGetString(GL_RENDERER);
    if (!gles_renderer) gles_renderer = "unknown";
    void_log("[gl] %s / %s / %s (%s)", glGetString(GL_VENDOR), gles_renderer, glGetString(GL_VERSION),
        window_mode ? "window" : "pbuffer");
    void_android_gpu_strings(gles_renderer, (const char *)glGetString(GL_VERSION));
    if (window_mode) {
        EGLint red = -1, alpha = -1;
        eglGetConfigAttrib(egl_display, egl_config, EGL_RED_SIZE, &red);
        eglGetConfigAttrib(egl_display, egl_config, EGL_ALPHA_SIZE, &alpha);
        void_log("[gl] EGL config red=%d alpha=%d", red, alpha);
    }
    GLint value = 0;
    glGetIntegerv(GL_MAX_TEXTURE_SIZE, &value); d3d_gl_limits.max_texture = (uint32_t)value;
    glGetIntegerv(GL_MAX_3D_TEXTURE_SIZE, &value); d3d_gl_limits.max_3d_texture = (uint32_t)value;
    glGetIntegerv(GL_MAX_DRAW_BUFFERS, &value); d3d_gl_limits.max_draw_buffers = (uint32_t)value;
    const char *extensions = (const char *)glGetString(GL_EXTENSIONS);
    gles_level_init(extensions, level_cap, ignore_extensions);
    if (has_extension(extensions, "GL_OES_texture_view"))
        srgb_texture_view = (PFNGLTEXTUREVIEWOESPROC)eglGetProcAddress("glTextureViewOES");
    else if (has_extension(extensions, "GL_EXT_texture_view"))
        srgb_texture_view = (PFNGLTEXTUREVIEWOESPROC)eglGetProcAddress("glTextureViewEXT");
    srgb_write_control = has_extension(extensions, "GL_EXT_sRGB_write_control");
    srgb_override = has_extension(extensions, "GL_EXT_texture_format_sRGB_override");
    srgb_decode = has_extension(extensions, "GL_EXT_texture_sRGB_decode");
    srgb_s3tc = has_extension(extensions, "GL_EXT_texture_compression_s3tc_srgb");
    void_log("[gl] sRGB: texture views=%d write control=%d", srgb_texture_view != NULL, srgb_write_control);
    find_s3tc_formats(extensions);
    gpu_profile_init(extensions);
    d3d_gl_limits.astc_ldr = extensions && strstr(extensions, "GL_KHR_texture_compression_astc_ldr") != NULL;
    find_astc_for_dxt();
    find_anisotropy();
#ifdef D3DUSAGE_RESOLVE_ONLY
    msrtt_texture = NULL; msrtt_storage = NULL; msrtt_max_samples = 0;
    msaa_path_logged = 0;
    const char *msrtt_env = getenv("CRASHDAY_GLES_MSRTT");
    if (!ignore_extensions && (!msrtt_env || strcmp(msrtt_env, "0")) &&
        (has_extension(extensions, "GL_EXT_multisampled_render_to_texture") ||
         has_extension(extensions, "GL_EXT_multisampled_render_to_texture2"))) {
        msrtt_texture = (PFNGLFRAMEBUFFERTEXTURE2DMULTISAMPLEEXTPROC)eglGetProcAddress("glFramebufferTexture2DMultisampleEXT");
        msrtt_storage = (PFNGLRENDERBUFFERSTORAGEMULTISAMPLEEXTPROC)eglGetProcAddress("glRenderbufferStorageMultisampleEXT");
        if (msrtt_texture && msrtt_storage) glGetIntegerv(GL_MAX_SAMPLES_EXT, &msrtt_max_samples);
    }
#endif
    find_multisample_modes();
    void_log("[gl] limits: texture %u, 3D texture %u, draw buffers %u, ASTC %s, anisotropy %g", d3d_gl_limits.max_texture,
        d3d_gl_limits.max_3d_texture, d3d_gl_limits.max_draw_buffers, d3d_gl_limits.astc_ldr ? "yes" : "no", max_anisotropy);
    trace_textures = getenv("VOID_TRACE_TEXTURES") != NULL;
    debug_noalpha = getenv("VOID_DEBUG_NOALPHA") != NULL;
    debug_nodepth = getenv("VOID_DEBUG_NODEPTH") != NULL;
    debug_nocull = getenv("VOID_DEBUG_NOCULL") != NULL;
    trace_diff = getenv("VOID_TRACE_DIFF") != NULL;
    const char *dump = getenv("VOID_DUMP_FRAMES");
    dump_every = dump ? atoi(dump) : 0;
    const char *trace = getenv("VOID_TRACE_FRAME");
    if (trace) trace_frame = (uint32_t)strtoul(trace, NULL, 10);
    glGetIntegerv(GL_MAX_COMBINED_TEXTURE_IMAGE_UNITS, &value);
    upload_unit = value > 32 ? 31u : (GLuint)(value > 21 ? value - 1 : 21);
    glGenVertexArrays(1, &vao);
    glBindVertexArray(vao);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    effect_neutral_init();
    return 1;
}

static void run_gl_init(void *ok) { *(int *)ok = gl_init(); }

/* Port frame limits (android_main.c port_fps_allowed): 30, 40, 45, 50, 60, 75, 90, 120; anything else is 60. */
static float gl_fps_allowed(float fps)
{
    float r = roundf(fps);
    if (fabsf(fps - r) < .01f && (r == 30.0f || r == 40.0f || r == 45.0f || r == 50.0f || r == 60.0f || r == 75.0f || r == 90.0f || r == 120.0f)) return r;
    return 60.0f;
}

int d3d_gl_init(void)
{
    const char *limit = getenv("CRASHDAY_FPS_LIMIT");
    if (limit) {
        char *end;
        float value = strtof(limit, &end);
        if (end != limit && !*end && isfinite(value) && value >= 1 && value <= 1000) atomic_store(&frame_limit, gl_fps_allowed(value));
    }
    atomic_store(&pace_restart, 1);
    d3d_rt_start();
    int ok = 0;
    /* The launcher's renderer failure policy (cdr_renderer_failure.c): a renderer that cannot start stops this
       start, and the launcher offers the next one; the other backend never takes its place. */
    cdr_renderer_failure_init();
    if (cdr_renderer_qa_start()) cdr_start_error("QA debug.crashday.renderer_fail: %s did not start", cdr_renderer_is_vulkan() ? "Vulkan" : "OpenGL ES");
    else d3d_rt_sync(run_gl_init, &ok);
    if (!ok) {
        void_log("[gl] renderer did not start: %s", cdr_start_error_text()[0] ? cdr_start_error_text() : "no reason given");
        if (!cdr_start_error_text()[0]) cdr_start_error("%s did not start (see crashday.log)", cdr_renderer_is_vulkan() ? "Vulkan" : "OpenGL ES");
        cdr_renderer_failed(0, cdr_start_error_text());
    }
    d3d_rt_settle();
    return ok;
}

static void run_present_interval(void *args)
{
    egl_swap_interval = *(const int *)args;
    egl_swap_applied = -1;   /* applied before the next swap, with the current limit and display rate */
    void_log("[gl] frame limit %.0f, game swap interval %d", effective_frame_limit(), egl_swap_interval);
}

void d3d_gl_set_present_interval(uint32_t interval)
{
    int swap = interval == 0x80000000u ? 0 : 1;
    atomic_store(&pace_restart, 1);
    d3d_rt_call(run_present_interval, &swap, sizeof swap);
}

GLenum d3d_gl_error(void);
static void run_gl_error(void *out) { lean_errors_open = 0; *(GLenum *)out = glGetError(); }
GLenum d3d_gl_error(void)
{
    GLenum e = GL_NO_ERROR;
    d3d_rt_sync(run_gl_error, &e);
    return e;
}

/* ------------------------------------------------------------- targets */
static GLuint fbo, read_fbo, draw_fbo;

static void attach(GLenum fb_target, GLenum attachment, d3d_surface *s)
{
    /* Scratch FBOs must not retain smaller attachments from an earlier blit. */
    glFramebufferTexture2D(fb_target, GL_DEPTH_STENCIL_ATTACHMENT, GL_TEXTURE_2D, 0, 0);
    GLenum buffer = attachment == GL_COLOR_ATTACHMENT0 ? GL_COLOR_ATTACHMENT0 : GL_NONE;
    if (buffer == GL_NONE) glFramebufferTexture2D(fb_target, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, 0, 0);
    if (fb_target != GL_READ_FRAMEBUFFER) glDrawBuffers(1, &buffer);
    if (fb_target != GL_DRAW_FRAMEBUFFER) glReadBuffer(buffer);
    if (!s) { glFramebufferTexture2D(fb_target, attachment, GL_TEXTURE_2D, 0, 0); return; }
    GLenum target;
    GLint level, layer;
    GLuint tex = d3d_surface_gl_texture(s, &target, &level, &layer);
    if (target == GL_RENDERBUFFER) glFramebufferRenderbuffer(fb_target, attachment, GL_RENDERBUFFER, tex);
    else if (target == GL_TEXTURE_3D) glFramebufferTextureLayer(fb_target, attachment, tex, level, layer);
#ifdef D3DUSAGE_RESOLVE_ONLY
    else if (s->msrtt && fb_target != GL_READ_FRAMEBUFFER)
        msrtt_texture(fb_target, attachment, target, tex, level, (GLsizei)s->multisample);
#endif
    else glFramebufferTexture2D(fb_target, attachment, target, tex, level);
}

static GLenum depth_attachment(const d3d_surface *s)
{
    return s && s->fmt && s->fmt->stencil ? GL_DEPTH_STENCIL_ATTACHMENT : GL_DEPTH_ATTACHMENT;
}

#define RDEV d3d_rt_device()
static void attach_read(GLenum point, d3d_surface *source);
static void release_draw_color(d3d_device *dev, d3d_surface *surface);

/* ------------------------------------------------------------- tracing
 * VOID_TRACE_FRAME=N logs every target change, clear, draw and blit of frame
 * N and dumps each render target when the frame leaves it (and the back
 * buffer at present) to <data>/frames/trace_N_SEQ.bmp, clamped to [0, 1]. */
static uint32_t trace_frame = 0xFFFFFFFFu;
static unsigned trace_seq;
static d3d_surface *trace_rt;

static int tracing(d3d_device *d) { return d->frame == trace_frame; }
void d3d_shader_trace(void);

/* VOID_TRACE_DIFF: render target 0 before each traced draw, to report what
 * the draw changed. */
static uint8_t *trace_before;
static uint32_t trace_before_w, trace_before_h;

static int trace_read_rt0(d3d_device *d, uint8_t **out, uint32_t *w, uint32_t *h)
{
    d3d_surface *s = d->rt[0];
    if (!s || !s->fmt || s->fmt->is_float || s->fmt->depth) return 0;
    *w = s->width; *h = s->height;
    *out = (uint8_t *)malloc((size_t)s->width * s->height * 4);
    if (s->multisample) {
        if (!read_fbo) { glGenFramebuffers(1, &read_fbo); glGenFramebuffers(1, &draw_fbo); }
        attach_read(GL_COLOR_ATTACHMENT0, s);
    }
    glReadBuffer(GL_COLOR_ATTACHMENT0);
    glReadPixels(0, 0, (GLsizei)s->width, (GLsizei)s->height, GL_RGBA, GL_UNSIGNED_BYTE, *out);
    int ok = glGetError() == GL_NO_ERROR;
    if (s->multisample) { glBindFramebuffer(GL_FRAMEBUFFER, fbo); d->fbo_dirty = 1; }
    return ok;
}

/* Whether the current frame is being traced (for the other D3D9 files). */
int d3d_trace_active(void) { return g_d3d_device && tracing(g_d3d_device); }

/* Trace the next frame (scripted "trace"). */
void d3d_request_trace(void) { if (g_d3d_device) trace_frame = g_d3d_device->frame + 1; }
static void run_request_trace(void *unused) { (void)unused; d3d_request_trace(); }

/* QA marker: x y drawable_width drawable_height, in screenshot top-left pixels.
 * Keep the dimensions in the request so an orientation/size change rejects it. */
static uint32_t trace_pixel[4], trace_pixel_frame = UINT32_MAX;
static unsigned trace_pixel_draws, trace_pixel_changes, trace_pixel_skipped;

static int trace_pixel_parse(const char *text, uint32_t out[4])
{
    uint32_t parsed[4];
    const unsigned char *p = (const unsigned char *)text;
    for (unsigned i = 0; i < 4; ++i) {
        while (isspace(*p)) ++p;
        if (*p < '0' || *p > '9') return 0;
        uint64_t value = 0;
        do { value = value * 10 + *p++ - '0'; if (value > INT32_MAX) return 0; }
        while (*p >= '0' && *p <= '9');
        parsed[i] = (uint32_t)value;
        if (*p && !isspace(*p)) return 0;
    }
    while (isspace(*p)) ++p;
    if (*p || !parsed[2] || !parsed[3] || parsed[0] >= parsed[2] || parsed[1] >= parsed[3]) return 0;
    memcpy(out, parsed, sizeof parsed);
    return 1;
}

static int trace_pixel_map(const uint32_t point[4], uint32_t bw, uint32_t bh,
                           uint32_t tw, uint32_t th, uint32_t xy[2])
{
    if (!bw || !bh || !tw || !th || !point[2] || !point[3] ||
        point[2] > INT32_MAX || point[3] > INT32_MAX || point[0] >= point[2] || point[1] >= point[3]) return 0;
    /* Match the present blit's float scale and integer rectangle exactly. */
    float scale = fminf((float)point[2] / bw, (float)point[3] / bh);
    uint32_t dw = (uint32_t)((float)bw * scale), dh = (uint32_t)((float)bh * scale);
    if (!dw || !dh || dw > point[2] || dh > point[3]) return 0;
    uint32_t left = (point[2] - dw) / 2;
    uint32_t top = point[3] - ((point[3] - dh) / 2 + dh);
    if (point[0] < left || point[0] - left >= dw || point[1] < top || point[1] - top >= dh) return 0;
    xy[0] = (uint32_t)(((uint64_t)(point[0] - left) * 2 + 1) * tw / ((uint64_t)dw * 2));
    /* Offscreen row zero is screen TOP: vpFlip=-1 and Present flips the blit.
     * Thus this FBO read uses y directly, not the window's height-1-y. */
    xy[1] = (uint32_t)(((uint64_t)(point[1] - top) * 2 + 1) * th / ((uint64_t)dh * 2));
    return xy[0] < tw && xy[1] < th;
}

static void run_request_pixel_trace(void *args)
{
    const uint32_t *point = (const uint32_t *)args;
    d3d_device *d = RDEV;
    EGLint w = 0, h = 0;
    if (window_mode && egl_surface != EGL_NO_SURFACE) {
        eglQuerySurface(egl_display, egl_surface, EGL_WIDTH, &w);
        eglQuerySurface(egl_display, egl_surface, EGL_HEIGHT, &h);
    }
    uint32_t xy[2];
    if (!d || !d->backbuffer || w <= 0 || h <= 0 || (uint32_t)w != point[2] || (uint32_t)h != point[3] ||
        !trace_pixel_map(point, d->backbuffer->width, d->backbuffer->height,
                         d->backbuffer->width, d->backbuffer->height, xy)) {
        void_log("[pixel-trace] rejected: drawable mismatch or point outside presented image");
        return;
    }
    memcpy(trace_pixel, point, sizeof trace_pixel);
    trace_pixel_frame = trace_frame = d->frame + 1;
    trace_pixel_draws = trace_pixel_changes = trace_pixel_skipped = 0;
    void_log("[pixel-trace] begin frame=%u screen-top-left=%u,%u drawable=%ux%u backbuffer=%ux%u fbo-read=%u,%u maxDraws=4096",
        trace_pixel_frame, point[0], point[1], point[2], point[3], d->backbuffer->width, d->backbuffer->height, xy[0], xy[1]);
}

static uint32_t shader_tag(const void *shader)
{
    if (!shader) return 0;
    const d3d_shader *sh = (const d3d_shader *)shader;
    uint32_t h = 2166136261u;
    for (uint32_t i = 0; i < sh->size; ++i) h = (h ^ sh->bytecode[i]) * 16777619u;
    return h;
}

/* P3k opt-in draw identities. All helpers execute on the render thread.
 * Read once at first draw/upload; absent flag costs one branch thereafter.
 * Original upload bytes are observed by the companion resource.c hunk before
 * conversion. No GL readback, format expansion, pitch padding or transcoding. */
typedef struct drawid_texture_entry {
    d3d_texture *object;
    GLuint gl;
    uint8_t *bytes, *known;
    size_t size;
    uint64_t hash;
    int valid;
    struct drawid_texture_entry *next;
} drawid_texture_entry;
static drawid_texture_entry *drawid_cache[4096];
static size_t drawid_bytes;
static uint32_t drawid_frames[4096], drawid_count, drawid_frame = UINT32_MAX, drawid_seq;
static int drawid_initialized, drawid_enabled;
/* Diagnostic writes are bounded per process: 256 MiB original textures,
 * 128 MiB small BMPs, 32 MiB constants and 64 MiB trace (one draw overshoot).
 * Refuse a new session below 1 GiB free; leave space for player saves. */
static FILE *drawid_file;
static size_t drawid_image_bytes, drawid_constant_bytes;
static GLuint drawid_gpu_saved[64];
static unsigned drawid_gpu_count;
static uint32_t drawid_live_start, drawid_live_count, drawid_live_stride = 1;
static uint32_t drawid_progress_first = 1, drawid_progress_last;
static uint64_t drawid_saved[1024];
static unsigned drawid_saved_count;
static size_t drawid_saved_bytes;
static void drawid_capture(d3d_device *d, d3d_surface *s, const char *label, unsigned seq);
static int drawid_selected(uint32_t frame)
{
    if (drawid_live_count && frame >= drawid_live_start &&
        (frame - drawid_live_start) / drawid_live_stride < drawid_live_count &&
        (frame - drawid_live_start) % drawid_live_stride == 0) return 1;
    for (uint32_t i = 0; i < drawid_count; ++i) if (drawid_frames[i] == frame) return 1;
    return 0;
}
static void drawid_save(drawid_texture_entry *e, d3d_texture *t)
{
    if (!e || !e->valid || !t || (t->usage & 3u)) return;
    for (unsigned i = 0; i < drawid_saved_count; ++i) if (drawid_saved[i] == e->hash) return;
    if (drawid_saved_count == 1024 || drawid_saved_bytes + e->size > 256u * 1024u * 1024u) return;
    char path[1100];
    snprintf(path, sizeof path, "%s/drawid", void_data_dir()); mkdir(path, 0775);
    snprintf(path, sizeof path, "%s/drawid/tex_%08X%08X_%u_%u_%u.bin", void_data_dir(),
        (uint32_t)(e->hash >> 32), (uint32_t)e->hash, t->width, t->height, t->format);
    FILE *f = fopen(path, "wb");
    if (!f) return;
    size_t written = fwrite(e->bytes, 1, e->size, f); fclose(f);
    if (written == e->size) { drawid_saved[drawid_saved_count++] = e->hash; drawid_saved_bytes += e->size; }
}

static void drawid_init(void)
{
    if (drawid_initialized) return;
    drawid_initialized = 1;
    char path[256];
    /* Android UID = user * 100000 + app; resolves the app's internal files dir. */
    snprintf(path, sizeof path, "/data/user/%u/org.splitsecond.port/files/draw-id-trace", (unsigned)getuid() / 100000);
    FILE *flag = fopen(path, "rb");
    if (!flag) return;
    char text[65536];
    size_t bytes = fread(text, 1, sizeof text - 1, flag);
    int complete = !ferror(flag) && fgetc(flag) == EOF;
    fclose(flag);
    text[bytes] = 0;
    if (!complete || memchr(text, 0, bytes)) return;
    char *p = text;
    while (*p) {
        while (isspace((unsigned char)*p)) ++p;
        if (!*p) break;
        if (!isdigit((unsigned char)*p) || drawid_count == 4096) { drawid_count = 0; break; }
        errno = 0;
        char *end;
        unsigned long value = strtoul(p, &end, 10);
        if (errno || value > UINT32_MAX || (*end && !isspace((unsigned char)*end))) { drawid_count = 0; break; }
        drawid_frames[drawid_count++] = (uint32_t)value;
        p = end;
    }
    if (!drawid_count) { void_log("[drawid] rejected frame list"); return; }
    struct statvfs space;
    if (statvfs(void_data_dir(), &space) ||
        (uint64_t)space.f_bavail * space.f_frsize < UINT64_C(1024) * 1024 * 1024) {
        void_log("[drawid] disabled: at least 1 GiB free storage required"); return;
    }
    snprintf(path, sizeof path, "/data/user/%u/org.splitsecond.port/files/draw-id-trace.log", (unsigned)getuid() / 100000);
    drawid_file = fopen(path, "wb");
    if (!drawid_file) return;
    setvbuf(drawid_file, NULL, _IOFBF, 1024u * 1024u);
    drawid_enabled = 1;
    void_log("[drawid] enabled %u requested frames; FNV1a32 shaders, FNV1a64 CPU level0 bytes", drawid_count);
}

static unsigned drawid_bucket(const d3d_texture *t) { return ((uintptr_t)t >> 4) & 4095u; }

static drawid_texture_entry *drawid_find(d3d_texture *t)
{
    if (!t) return NULL;
    for (drawid_texture_entry *e = drawid_cache[drawid_bucket(t)]; e; e = e->next)
        if (e->object == t) return e;
    return NULL;
}

static void drawid_forget(GLuint gl)
{
    if (!drawid_enabled) return;
    for (unsigned bucket = 0; bucket < 4096; ++bucket) {
        drawid_texture_entry **link = &drawid_cache[bucket];
        while (*link) {
            drawid_texture_entry *e = *link;
            if (e->gl != gl) { link = &e->next; continue; }
            *link = e->next;
            drawid_bytes -= 2 * e->size;
            free(e->bytes); free(e->known); free(e);
        }
    }
}

/* Deliberately external: resource.c calls this on its render-thread record,
 * using original guest-layout data copied at Unlock, before conversion. */
void d3d_drawid_upload(d3d_texture *t, uint32_t face, uint32_t level,
    uint32_t x, uint32_t y, uint32_t w, uint32_t h, const uint8_t *data, uint32_t pitch, uint32_t discard)
{
    drawid_init();
    if (!drawid_enabled || !t || face || level || t->rtype != D3DRTYPE_TEXTURE || !t->fmt || t->native || (t->usage & 3u)) return;
    uint32_t row = d3d_format_pitch(t->fmt, t->width), rows = d3d_format_rows(t->fmt, t->height);
    size_t size = (size_t)row * rows;
    if (!size || size > 64u * 1024u * 1024u) return;
    drawid_texture_entry *e = drawid_find(t);
    if (!e) {
        if (drawid_bytes + size * 2 > 256u * 1024u * 1024u) return;
        e = calloc(1, sizeof *e);
        if (!e) return;
        e->bytes = calloc(1, size); e->known = calloc(1, size);
        if (!e->bytes || !e->known) { free(e->bytes); free(e->known); free(e); return; }
        e->object = t; e->gl = t->gl; e->size = size;
        unsigned bucket = drawid_bucket(t); e->next = drawid_cache[bucket]; drawid_cache[bucket] = e;
        drawid_bytes += 2 * size;
    }
    if (e->size != size) { e->valid = 0; return; }
    if (discard) memset(e->known, 0, size);
    uint32_t block = t->fmt->block_bytes;
    uint32_t unit = block ? block : t->fmt->bits / 8;
    uint32_t xx = block ? x / 4 : x, yy = block ? y / 4 : y;
    uint32_t rw = d3d_format_pitch(t->fmt, w), rh = d3d_format_rows(t->fmt, h);
    if (!unit || (size_t)xx * unit + rw > row || yy + rh > rows || pitch < rw) { e->valid = 0; return; }
    for (uint32_t j = 0; j < rh; ++j) {
        size_t at = (size_t)(yy + j) * row + xx * unit;
        memcpy(e->bytes + at, data + (size_t)j * pitch, rw);
        memset(e->known + at, 1, rw);
    }
    e->hash = UINT64_C(14695981039346656037); e->valid = 1;
    for (size_t i = 0; i < size; ++i) {
        if (!e->known[i]) e->valid = 0;
        e->hash = (e->hash ^ e->bytes[i]) * UINT64_C(1099511628211);
    }
}

static uint32_t drawid_shaders[1024];
static unsigned drawid_shader_count;
static void drawid_save_shader(d3d_shader *sh)
{
    if (!sh) return;
    uint32_t tag=shader_tag(sh);
    for (unsigned i=0;i<drawid_shader_count;++i) if(drawid_shaders[i]==tag) return;
    if(drawid_shader_count==1024) return;
    drawid_shaders[drawid_shader_count++]=tag;
    char path[1100]; snprintf(path,sizeof path,"%s/drawid",void_data_dir());mkdir(path,0775);
    snprintf(path,sizeof path,"%s/drawid/shader_%08X.bin",void_data_dir(),tag);
    FILE *f=fopen(path,"wb");if(f){fwrite(sh->bytecode,1,sh->size,f);fclose(f);}
    if(sh->source){
        snprintf(path,sizeof path,"%s/drawid/shader_%08X.glsl",void_data_dir(),tag);
        f=fopen(path,"wb");if(f){fwrite(sh->source,1,strlen(sh->source),f);fclose(f);}
    }
}
static void drawid_draw(d3d_device *d, uint32_t prim, uint32_t count, uint32_t vc, int indexed)
{
    drawid_init();
    if (!drawid_enabled) return;
    if (ftell(drawid_file) >= 64L * 1024 * 1024) {
        void_log("[drawid] stopped: 64 MiB trace budget; final frame %u is partial",d->frame);
        fclose(drawid_file); drawid_file=NULL; drawid_enabled=0; return;
    }
    if (drawid_frame != d->frame) {
        drawid_frame = d->frame; drawid_seq = 0; drawid_gpu_count = 0;
    }
    uint32_t seq = drawid_seq++;
    if (!drawid_selected(d->frame)) return;
    d3d_surface *rt = d->rt[0];
    drawid_save_shader(d->st.vs); drawid_save_shader(d->st.ps);
    char state_path[1100];
    snprintf(state_path,sizeof state_path,"%s/drawid/constants_%05u.bin",void_data_dir(),d->frame);
    size_t state_size=sizeof seq+sizeof d->st.vs_f+sizeof d->st.ps_f;
    FILE *state_file=drawid_live_count <= 1 && drawid_constant_bytes+state_size <= 32u*1024u*1024u ? fopen(state_path,seq ? "ab" : "wb") : NULL;
    if(state_file){fwrite(&seq,4,1,state_file);fwrite(d->st.vs_f,sizeof d->st.vs_f,1,state_file);
        fwrite(d->st.ps_f,sizeof d->st.ps_f,1,state_file);fclose(state_file);drawid_constant_bytes+=state_size;}
    fprintf(drawid_file, "[drawid] D f=%u d=%u vs=%08X ps=%08X rt=%ux%u:%u p=%u n=%u vc=%u ix=%u sw=%u be=%u src=%u dst=%u op=%u abe=%u asrc=%u adst=%u aop=%u cw=%u at=%u af=%u ar=%u zw=%u zf=%u\n",
        d->frame, seq, shader_tag(d->st.vs), shader_tag(d->st.ps), rt ? rt->width : 0, rt ? rt->height : 0, rt ? rt->format : 0,
        prim, count, vc, !!indexed, d->st.rs[194], d->st.rs[27], d->st.rs[19], d->st.rs[20], d->st.rs[171],
        d->st.rs[206], d->st.rs[207], d->st.rs[208], d->st.rs[209], d->st.rs[168],
        d->st.rs[15], d->st.rs[25], d->st.rs[24], d->st.rs[14], d->st.rs[23]);
    for (unsigned slot = 0; slot < 20; ++slot) {
        d3d_texture *t = d->st.textures[slot];
        drawid_texture_entry *e = drawid_find(t);
        int valid = e && e->valid && t && !(t->usage & 3u);
        uint64_t hash = valid ? e->hash : 0;
        if (t) {
            fprintf(drawid_file,"[drawid] R f=%u d=%u s=%u obj=%p gl=%u usage=%u pool=%u native=%p type=%u levels=%u\n",
                d->frame,seq,slot,(void *)t,t->gl,t->usage,t->pool,(void *)t->native,t->rtype,t->levels);
            if (drawid_live_count == 1 && t->rtype == D3DRTYPE_TEXTURE && t->format == 21 &&
                drawid_gpu_count < 64) {
                int seen=0; for(unsigned k=0;k<drawid_gpu_count;++k) if(drawid_gpu_saved[k]==t->gl) seen=1;
                if(!seen) {drawid_gpu_saved[drawid_gpu_count++]=t->gl;
                    char label[48];snprintf(label,sizeof label,"gpu_%u_s%u",t->gl,slot);
                    /* Surface COM wrappers are lazy and may have been released
                     * while the texture storage remains alive. A local level-0
                     * view observes that storage without creating guest objects. */
                    d3d_surface_rt alias = {0};
                    alias.s.dev=d; alias.s.width=t->width; alias.s.height=t->height;
                    alias.s.format=t->format; alias.s.fmt=t->fmt; alias.s.usage=t->usage;
                    alias.s.pool=t->pool; alias.s.container=t;
                    drawid_capture(d,t->surfaces && t->surfaces[0] ? t->surfaces[0] : &alias.s,label,seq);
                }
            }
        }
        if (valid) drawid_save(e, t);
        fprintf(drawid_file, "[drawid] T f=%u d=%u s=%u fmt=%u w=%u h=%u hash=%08X%08X valid=%u srgb=%u\n",
            d->frame, seq, slot, t ? t->format : 0, t ? t->width : 0, t ? t->height : 0,
            (uint32_t)(hash >> 32), (uint32_t)hash, valid, d->st.ss[slot][11]);
    }
}

static void trace_dump(d3d_device *d, d3d_surface *s, const char *why)
{
    if (!s || !s->fmt || s->fmt->depth) return;
    uint32_t w = s->width, h = s->height, rect[4] = { 0, 0, w, h };
    float *px = (float *)malloc((size_t)w * h * 16);
    if (!d3d_gl_read_rgba(s, rect, px)) {
        void_log("[trace] %s: surface %ux%u fmt %u unreadable", why, w, h, s->format);
        free(px);
        return;
    }
    float lo[4] = { 1e30f, 1e30f, 1e30f, 1e30f }, hi[4] = { -1e30f, -1e30f, -1e30f, -1e30f };
    for (size_t i = 0; i < (size_t)w * h; ++i)
        for (int k = 0; k < 4; ++k) {
            float v = px[4 * i + k];
            if (v < lo[k]) lo[k] = v;
            if (v > hi[k]) hi[k] = v;
        }
    char path[1100];
    snprintf(path, sizeof path, "%s/frames", void_data_dir());
    mkdir(path, 0775);
    snprintf(path, sizeof path, "%s/frames/trace_%u_%03u.bmp", void_data_dir(), d->frame, trace_seq++);
    FILE *f = fopen(path, "wb");
    if (f) {
        uint32_t row = w * 3, pad = (4 - row % 4) % 4, size = 54 + (row + pad) * h;
        uint8_t header[54] = { 'B', 'M' };
        memcpy(header + 2, &size, 4);
        uint32_t v = 54; memcpy(header + 10, &v, 4);
        v = 40; memcpy(header + 14, &v, 4);
        memcpy(header + 18, &w, 4); memcpy(header + 22, &h, 4);
        header[26] = 1; header[28] = 24;
        fwrite(header, 1, 54, f);
        uint8_t zero[4] = {0};
        for (uint32_t y = h; y-- > 0;) {
            for (uint32_t x = 0; x < w; ++x) {
                const float *c = px + 4 * ((size_t)y * w + x);
                uint8_t bgr[3];
                for (int k = 0; k < 3; ++k) {
                    float t = c[2 - k];
                    bgr[k] = (uint8_t)(t <= 0.0f ? 0 : t >= 1.0f ? 255 : t * 255.0f + 0.5f);
                }
                fwrite(bgr, 1, 3, f);
            }
            fwrite(zero, 1, pad, f);
        }
        fclose(f);
    }
    void_log("[trace] %s: %ux%u fmt %u -> %s  r[%g,%g] g[%g,%g] b[%g,%g] a[%g,%g]", why, w, h, s->format, path,
        lo[0], hi[0], lo[1], hi[1], lo[2], hi[2], lo[3], hi[3]);
    free(px);
}

/* What the render framebuffer object has attached. Re-attaching the very same
 * texture still ends a tiler's render pass (Mali stores and reloads every
 * tile), and the map set its depth surface ~290 times a frame: only real
 * changes reach GL. A deleted texture's name can come back, so deletion
 * forgets it (d3d_gl_forget_texture). */
typedef struct { GLuint tex; GLenum target; GLint level, layer; GLsizei samples; } fb_attachment;
static fb_attachment fb_color[4] = { { FB_UNKNOWN, 0, 0, 0 }, { FB_UNKNOWN, 0, 0, 0 }, { FB_UNKNOWN, 0, 0, 0 },
                                     { FB_UNKNOWN, 0, 0, 0 } };
static fb_attachment fb_depth = { FB_UNKNOWN, 0, 0, 0 };
static GLenum fb_depth_point = FB_UNKNOWN, fb_bufs[4];
static uint32_t fb_depth_w, fb_depth_h;
static int fb_depth_dropped = -1;
static GLsizei fb_buf_count = -1;
static int fb_srgb = -1;

/* gles-fbo-ring: the render passes take turns in this many framebuffer objects.
 * The Mali driver (r26) allows 12 unfinished passes per object. The next change
 * of its attachments then sleeps in steps of 0.5 ms until the GPU has finished
 * one. With one object for the whole frame the render thread stood there for
 * half of each frame, and the GPU ran dry while the first long pass of the next
 * frame was recorded. What is attached for a draw does not depend on the size
 * of the ring. The fb_* variables above describe the object that is bound; the
 * others have nothing attached. */
#define FB_RING 8
typedef struct { GLuint name; GLenum bufs[4]; GLsizei buf_count; } fb_object;
static fb_object fb_ring[FB_RING];
static int fb_ring_at, fb_ring_size = -1;

/* gles-fbo-keep: one framebuffer object per set of attachments, on PowerVR
 * (default there, 0 = off). Its driver builds the load, store and clear
 * programs of an object again after every change of an attachment, with fresh
 * device memory each time: in the menus 60 % of the render thread
 * (SetupFBOStaticPrograms and FreeFBOStaticPrograms, Pixel 10, 2026-12-24).
 * The fb_* variables describe the bound object; the others keep their
 * attachments, and an object that holds a deleted texture goes with it. */
#define FB_KEEP 48
typedef struct {
    GLuint name;
    GLenum bufs[4], depth_point;
    GLsizei buf_count;
    fb_attachment color[4], depth;
    uint32_t depth_w, depth_h;
    uint64_t used;
} fb_kept;
static fb_kept fb_keep[FB_KEEP];
static int fb_keep_at, fb_keep_mode = -1;
static uint64_t fb_keep_clock, fb_keep_made, fb_keep_dropped;
static void fb_keep_forget(GLuint tex);
static GLuint depth_feedback_source;
static int depth_feedback_valid;
/* Option gles-light-swap, d3d9_glswap.inc. */
static GLuint depth_moved;                /* this depth buffer holds what depth_feedback holds, one column further right */
#define STENCILS 4
static struct { GLuint tex; uint32_t value; } stencil_known[STENCILS];      /* the whole stencil of these depth buffers has one value */
static unsigned stencil_next;
static void stencil_forget(GLuint tex)
{
    for (unsigned i = 0; i < STENCILS; ++i) if (stencil_known[i].tex == tex) stencil_known[i].tex = 0;
}

typedef struct { GLuint source, texture; int hardware_decode; } srgb_binding;
typedef struct srgb_view_entry {
    GLuint source, view;
    GLenum target;
    int override;
    srgb_binding binding; /* Persistent pixel decision, including hardware failure. */
    struct srgb_view_entry *next;
} srgb_view_entry;
static srgb_view_entry *srgb_views[256];

/* Direct-mapped accelerator only: collisions reload the persistent decision
 * from srgb_views. Both caches are invalidated with the storage name. */
static srgb_binding srgb_bindings[4096];

/* A view shares immutable storage: writes and linear/sRGB reads observe the
 * same bytes without copies, CPU conversion, or conversion after filtering. */
static GLuint srgb_storage_view(GLuint source, GLenum target, uint32_t levels, GLenum internal)
{
    if (!source || !srgb_texture_view) return 0;
    unsigned bucket = source & 255u;
    for (srgb_view_entry *v = srgb_views[bucket]; v; v = v->next)
        if (v->source == source) return v->view;
    GLuint view = 0;
    if (!gles_srgb_legacy()) while (glGetError() != GL_NO_ERROR) {}
    glGenTextures(1, &view);
    srgb_texture_view(view, target, source, internal, 0, levels, 0,
        target == GL_TEXTURE_CUBE_MAP ? 6 : 1);
    GLenum error = glGetError();
    if (error) {
        glDeleteTextures(1, &view);
        void_log("[gl] sRGB view failed texture=%u target=%X error=%X", source, target, error);
        return 0;
    }
    d3d_gl_upload_unit();
    glBindTexture(target, source);
    GLint swizzle[4];
    for (unsigned i = 0; i < 4; ++i) glGetTexParameteriv(target, GL_TEXTURE_SWIZZLE_R + i, &swizzle[i]);
    glBindTexture(target, view);
    for (unsigned i = 0; i < 4; ++i) glTexParameteri(target, GL_TEXTURE_SWIZZLE_R + i, swizzle[i]);
    glTexParameteri(target, GL_TEXTURE_MAX_LEVEL, (GLint)levels - 1);
    /* Upload-unit binds bypass unit_tex just like resource uploads. */
    unit_tex[upload_unit] = 0;
    srgb_view_entry *v = (srgb_view_entry *)calloc(1, sizeof *v);
    if (!v) { glDeleteTextures(1, &view); return 0; }
    *v = (srgb_view_entry){.source=source, .view=view, .target=target, .next=srgb_views[bucket]};
    srgb_views[bucket] = v;
    void_log("[gl] sRGB %s view texture=%u view=%u levels=%u", internal == GL_SRGB8_ALPHA8 ? "RGBA8" : "ASTC", source, view, levels);
    return view;
}

static GLuint srgb_rgba_view(GLuint source, GLenum target, uint32_t levels)
{
    return srgb_storage_view(source, target, levels, GL_SRGB8_ALPHA8);
}

/* The sRGB view of a texture whose storage can have one, 0 for the others. */
static GLuint srgb_texture_storage_view(const d3d_texture *t)
{
    if (t->fmt->internal != GL_RGBA8 || (TEX_RT(t)->rt_native && !TEX_RT(t)->astc)) return 0;
    return srgb_storage_view(t->gl, t->target, t->levels - TEX_RT(t)->rt_mip_skip,
        TEX_RT(t)->astc ? GL_COMPRESSED_SRGB8_ALPHA8_ASTC_4x4_KHR : GL_SRGB8_ALPHA8);
}

/* S3TC storage is mutable on DXT-only GLES drivers, so texture views cannot
 * alias it. The override makes the storage sRGB for sampling; per-sampler
 * DECODE/SKIP_DECODE then permits simultaneous linear and sRGB bindings. */
static int srgb_compressed_override(d3d_texture *t)
{
    if (!srgb_override || !srgb_decode || !srgb_s3tc) return 0;
    const d3d_native_format *n = TEX_RT(t)->rt_native;
    if (!n || n->internal < 0x83F0 || n->internal > 0x83F3) return 0;
    unsigned bucket = t->gl & 255u;
    for (srgb_view_entry *v = srgb_views[bucket]; v; v = v->next)
        if (v->source == t->gl) {
            if (v->binding.source) return v->binding.hardware_decode;
            if (v->override) return 1;
        }
    d3d_gl_upload_unit();
    glBindTexture(t->target, t->gl);
    if (!gles_srgb_legacy()) while (glGetError() != GL_NO_ERROR) {}
    glTexParameteri(t->target, GL_TEXTURE_FORMAT_SRGB_OVERRIDE_EXT, GL_SRGB);
    unit_tex[upload_unit] = 0;
    if (!gles_srgb_legacy() && glGetError() != GL_NO_ERROR) return 0;
    srgb_view_entry *v = (srgb_view_entry *)calloc(1, sizeof *v);
    if (!v) void_fatal("Cannot track GLES sRGB texture state");
    *v = (srgb_view_entry){.source=t->gl, .target=t->target, .override=1, .next=srgb_views[bucket]};
    srgb_views[bucket] = v;
    return 1;
}

static srgb_binding srgb_pixel_binding(d3d_texture *t)
{
    srgb_binding *b = &srgb_bindings[t->gl & 4095u];
    if (b->source == t->gl) return *b;
    unsigned bucket = t->gl & 255u;
    for (srgb_view_entry *v = srgb_views[bucket]; v; v = v->next)
        if (v->source == t->gl && v->binding.source) return *b = v->binding;
    srgb_binding next = {t->gl, t->gl, 0};
    if (t->fmt->internal == GL_RGBA8 && (!TEX_RT(t)->rt_native || TEX_RT(t)->astc)) {
        GLuint view = srgb_texture_storage_view(t);
        if (view) { next.texture = view; next.hardware_decode = 1; }
    } else next.hardware_decode = srgb_compressed_override(t);
    /* A successful view/override may have just installed the storage entry.
     * Also install one on failure, so an accelerator collision cannot retry. */
    srgb_view_entry *v = srgb_views[bucket];
    while (v && v->source != t->gl) v = v->next;
    if (!v) {
        v = (srgb_view_entry *)calloc(1, sizeof *v);
        if (!v) void_fatal("Cannot track GLES sRGB texture state");
        *v = (srgb_view_entry){.source=t->gl, .target=t->target, .next=srgb_views[bucket]};
        srgb_views[bucket] = v;
    }
    v->binding = next;
    *b = next;
    return next;
}

static fb_attachment attachment_of(d3d_surface *s)
{
    fb_attachment a = { 0, GL_TEXTURE_2D, 0, 0 };
    if (s) a.tex = d3d_surface_gl_texture(s, &a.target, &a.level, &a.layer);
#ifdef D3DUSAGE_RESOLVE_ONLY
    if (s && (a.target == GL_RENDERBUFFER || s->msrtt)) a.samples = (GLsizei)s->multisample;
#endif
    return a;
}

static int same_attachment(fb_attachment a, fb_attachment b)
{
    return a.tex == b.tex && a.target == b.target && a.level == b.level && a.layer == b.layer && a.samples == b.samples;
}

static void put_attachment(GLenum point, fb_attachment a)
{
    if (!a.tex) glFramebufferTexture2D(GL_FRAMEBUFFER, point, GL_TEXTURE_2D, 0, 0);
    else if (a.target == GL_RENDERBUFFER) glFramebufferRenderbuffer(GL_FRAMEBUFFER, point, GL_RENDERBUFFER, a.tex);
    else if (a.target == GL_TEXTURE_3D) glFramebufferTextureLayer(GL_FRAMEBUFFER, point, a.tex, a.level, a.layer);
#ifdef D3DUSAGE_RESOLVE_ONLY
    else if (a.samples) msrtt_texture(GL_FRAMEBUFFER, point, a.target, a.tex, a.level, a.samples);
#endif
    else glFramebufferTexture2D(GL_FRAMEBUFFER, point, a.target, a.tex, a.level);
}

static void post_forget(GLuint tex);
static void scene_forget(GLuint tex);
static void card_texture_written(GLuint tex);      /* d3d9_glcards.inc */
void d3d_gl_forget_texture(GLuint tex)
{
    if (srgb_bindings[tex & 4095u].source == tex) srgb_bindings[tex & 4095u].source = 0;
    for (int i = 0; gl_lean && i < 32; ++i) for (int a = 0; a < 5; ++a)
        if (lean_complete[i].word[1 + 8 * a] == tex) lean_complete[i].word[0] = 0;
    drawid_forget(tex);
    card_texture_written(tex);
    post_forget(tex);
    scene_forget(tex);
    if (depth_feedback_source == tex) { depth_feedback_source = 0; depth_feedback_valid = 0; }
    if (depth_moved == tex) depth_moved = 0;
    stencil_forget(tex);
    srgb_view_entry **link = &srgb_views[tex & 255u];
    while (*link) {
        srgb_view_entry *v = *link;
        if (v->source != tex) { link = &v->next; continue; }
        *link = v->next;
        /* Remove the entry before recursively invalidating its view name. */
        d3d_gl_forget_texture(v->view);
        glDeleteTextures(1, &v->view);
        free(v);
        break;
    }
    for (int i = 0; i < 32; ++i) if (unit_tex[i] == tex || unit_storage[i] == tex) {
        unit_tex[i] = unit_storage[i] = 0;   /* deletion unbinds it everywhere */
    }
    for (int i = 0; i < 4; ++i) if (fb_color[i].tex == tex) fb_color[i].tex = FB_UNKNOWN;
    fb_keep_forget(tex);
    if (fb_depth.tex == tex) {
        fb_depth.tex = FB_UNKNOWN; fb_depth_point = FB_UNKNOWN;
        fb_depth_w = fb_depth_h = 0;
    }
}

static d3d_surface *scene_color, *scene_depth;
static d3d_surface *color_feedback[4];
static d3d_surface *depth_feedback;
static int scene_phase, scene_promoted;
static uint64_t post_promotion_draws, post_promotion_frame_draws, post_promotion_max;
static unsigned post_promotion_presents;
static int post_promotion_seen;

static void note_post_promotion_draw(d3d_device *d)
{
    if (scene_promoted && d->st.rs[7] && d->auto_depth && d->ds == d->auto_depth) {
        ++post_promotion_frame_draws;
        post_promotion_seen = 1;
    }
}

static void post_promotion_present(void)
{
    post_promotion_draws += post_promotion_frame_draws;
    if (post_promotion_frame_draws > post_promotion_max) post_promotion_max = post_promotion_frame_draws;
    post_promotion_frame_draws = 0;
    ++post_promotion_presents;
    if (post_promotion_presents % 300 == 0) {
        if (post_promotion_draws)
            void_log("[gl] post-promotion depth-tested draws: %llu in last 300 frames (max %llu per frame)",
                (unsigned long long)post_promotion_draws, (unsigned long long)post_promotion_max);
        post_promotion_draws = post_promotion_max = 0;
    }
    if (post_promotion_presents == 600 && !post_promotion_seen)
        void_log("[gl] post-promotion depth-tested draws: none in first 600 frames");
}

static int ui_depth_copy(void)
{
    static int mode;
    if (!mode) {
        const char *value = getenv("CRASHDAY_UI_DEPTH");
        mode = 1;
        if (value && (!strcmp(value, "copy") || !strcmp(value, "1"))) mode = 1;
        else if (value && (!strcmp(value, "clear") || !strcmp(value, "2"))) mode = 2;
        void_log("[gl] ui depth promotion: %s (%s)", mode == 1 ? "copy" : "clear",
            cdr_renderer_is_vulkan() ? "vulkan" : "gles");
    }
    return mode == 1;
}
static _Atomic uint64_t scene_ui_scale_bits = 0x3F8000003F800000ull;

static void publish_ui_scale(d3d_device *d)
{
    float scale[2] = {1.0f, 1.0f};
    if (!scene_phase && !scene_promoted && scene_color && d && d->backbuffer) {
        scale[0] = (float)d->backbuffer->width / scene_color->width;
        scale[1] = (float)d->backbuffer->height / scene_color->height;
    }
    uint64_t bits;
    memcpy(&bits, scale, sizeof bits);
    atomic_store_explicit(&scene_ui_scale_bits, bits, memory_order_release);
}

static d3d_surface *ui_surface(d3d_device *d, d3d_surface *surface)
{
    if (scene_phase || scene_promoted) return surface;
    if (surface == d->backbuffer && scene_color) return scene_color;
    if (surface == d->auto_depth && scene_depth) return scene_depth;
    return surface;
}

typedef struct { d3d_surface *color[4], *depth; } gl_targets;

static int undersized_depth(const gl_targets *targets)
{
    return targets->depth && targets->color[0] &&
        (targets->depth->width < targets->color[0]->width || targets->depth->height < targets->color[0]->height);
}

static gl_targets draw_targets(d3d_device *d)
{
    gl_targets targets;
    for (int i = 0; i < 4; ++i) targets.color[i] = ui_surface(d, d->rt[i]);
    targets.depth = ui_surface(d, d->ds);
    return targets;
}

static void bind_draw_targets_mode(d3d_device *dev, const gl_targets *targets, int need_depth);
static int pass_opened;
#include "d3d9_gloom.inc"
#include "d3d9_msaa.inc"
#include "fsr1_programs.inc"
#include "d3d9_fsr1.inc"

/* GPU writes invalidate the derived levels even when the FBO binding is unchanged. */
static uint64_t livery_write_serial;
static void card_surface_written(const d3d_surface *s);    /* d3d9_glcards.inc */
static void surface_written(d3d_surface *s)
{
    if (s && s->container) {
        __atomic_store_n(&s->container->lockshadow_gpu, 1, __ATOMIC_RELEASE);
        __atomic_fetch_add(&s->container->lockshadow_generation, 1, __ATOMIC_RELEASE);
    }
    /* A global serial prevents accidental hits when a source object is freed
     * and its host/guest address is reused. Any level write invalidates all. */
    extern int ss_livery_cache(void);
    if (s && ss_livery_cache()) {
        uint64_t serial=++livery_write_serial;
        if(s->container) s->container->livery_write_generation=serial;
        else s->livery_write_generation=serial;
    }
    if (s && s->fmt && s->fmt->depth) {
        GLuint tex = attachment_of(s).tex;
        if (tex == depth_feedback_source) depth_feedback_valid = 0;
        if (tex == depth_moved) depth_moved = 0;
    }
    multisample_written(s);
    card_surface_written(s);
    if (s && s->container && s->level == 0 && (s->container->usage & D3DUSAGE_AUTOGENMIPMAP))
        s->container->mips_dirty = 1;
}

static void targets_written(d3d_device *d)
{
    for (int i = 0; i < 4; ++i) surface_written(ui_surface(d, d->rt[i]));
}

static void ui_rect(d3d_device *d, const uint32_t in[4], uint32_t out[4])
{
    if (scene_phase || scene_promoted || d->rt[0] != d->backbuffer || !scene_color) {
        memcpy(out, in, 4 * sizeof *out);
        return;
    }
    for (int i = 0; i < 4; ++i)
        out[i] = (uint32_t)lround((double)(int32_t)in[i] * (i & 1 ?
            (double)scene_color->height / d->backbuffer->height : (double)scene_color->width / d->backbuffer->width));
}

d3d_surface *d3d_gl_ui_target(d3d_device *d, d3d_surface *surface)
{
    return ui_surface(d, surface);
}

void d3d_gl_ui_rect(d3d_device *d, const uint32_t in[4], uint32_t out[4])
{
    ui_rect(d, in, out);
}

void d3d_pace_arm(int live)
{
    window_mode = live ? 1 : 0;
    atomic_store(&surface_live, live ? 1 : 0);
    if (live) atomic_store(&pace_restart, 1);
}

static int trace_pixel_read(d3d_device *d, d3d_surface *s, uint8_t rgba[4], uint32_t xy[2])
{
    if (d->frame != trace_pixel_frame || d->rt[0] != d->backbuffer || trace_pixel_draws >= 4096) return 0;
    if (!s || !s->fmt || s->fmt->depth || s->fmt->is_float ||
        !trace_pixel_map(trace_pixel, d->backbuffer->width, d->backbuffer->height, s->width, s->height, xy)) return 0;
    if (s->multisample) {
        uint32_t rect[4] = {xy[0], xy[1], xy[0] + 1, xy[1] + 1};
        float pixel[4];
        if (!d3d_gl_read_rgba(s, rect, pixel)) return 0;
        for (int i = 0; i < 4; ++i) rgba[i] = (uint8_t)lroundf(fmaxf(0, fminf(1, pixel[i])) * 255);
        return 1;
    }
    GLint read_fb, draw_fb, read_buffer;
    glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &read_fb);
    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &draw_fb);
    if (!draw_fb) return 0;
    glBindFramebuffer(GL_READ_FRAMEBUFFER, (GLuint)draw_fb);
    glGetIntegerv(GL_READ_BUFFER, &read_buffer);
    glReadBuffer(GL_COLOR_ATTACHMENT0);
    glReadPixels((GLint)xy[0], (GLint)xy[1], 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
    GLenum error = glGetError();
    glReadBuffer((GLenum)read_buffer);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, (GLuint)read_fb);
    if (error) void_log("[pixel-trace] read error %04X", error);
    return error == GL_NO_ERROR;
}

static void scissor_box(d3d_device *d, int x, int y, int w, int h, GLint box[4])
{
    uint32_t in[4] = {(uint32_t)x, (uint32_t)y, (uint32_t)(x + w), (uint32_t)(y + h)}, out[4];
    ui_rect(d, in, out);
    box[0] = (GLint)out[0]; box[1] = (GLint)out[1];
    box[2] = (GLint)(out[2] - out[0]); box[3] = (GLint)(out[3] - out[1]);
}

static void ui_scissor(d3d_device *d, int x, int y, int w, int h)
{
    GLint box[4];
    scissor_box(d, x, y, w, h, box);
    glScissor(box[0], box[1], box[2], box[3]);
}

void d3d_gl_ui_scale(float out[2])
{
    uint64_t bits = atomic_load_explicit(&scene_ui_scale_bits, memory_order_acquire);
    memcpy(out, &bits, sizeof bits);
}

/* Promotion runs with scene_phase == -1, so these are the full-size targets. */
static void clear_ui_depth(d3d_device *d)
{
    d3d_surface *saved_rt[4], *saved_ds = d->ds;
    uint32_t saved_viewport[4], saved_scissor = d->st.rs[174];
    memcpy(saved_rt, d->rt, sizeof saved_rt);
    memcpy(saved_viewport, d->st.viewport, sizeof saved_viewport);
    d->rt[0] = d->backbuffer;
    for (int i = 1; i < 4; ++i) d->rt[i] = NULL;
    d->ds = d->auto_depth;
    d->st.viewport[0] = d->st.viewport[1] = 0;
    d->st.viewport[2] = d->backbuffer->width;
    d->st.viewport[3] = d->backbuffer->height;
    d->st.rs[174] = 0;
    d->fbo_dirty = 1;
    if (cdr_renderer_is_vulkan()) {
        cdr_vk_clear(d, 0, NULL, 2u | 4u, 0, 1.0f, 0);
    } else {
        d3d_gl_bind_targets(d);
        glDisable(GL_SCISSOR_TEST);
        glDepthMask(GL_TRUE);
        glClearDepthf(1.0f);
        GLbitfield mask = GL_DEPTH_BUFFER_BIT;
        if (gles_stencil_clear() && d->auto_depth->fmt && d->auto_depth->fmt->stencil) {
            glStencilMask(0xFF);
            glClearStencil(0);
            mask |= GL_STENCIL_BUFFER_BIT;
        }
        glClear(mask);
        surface_written(d->auto_depth);
        raster_state_valid = 0;
    }
    memcpy(d->rt, saved_rt, sizeof saved_rt);
    d->ds = saved_ds;
    memcpy(d->st.viewport, saved_viewport, sizeof saved_viewport);
    d->st.rs[174] = saved_scissor;
    d->fbo_dirty = 1;
}

static void gl_ui_pass(int enabled)
{
    d3d_device *d = RDEV;
    if (d && cdr_renderer_is_vulkan()) cdr_vk_ui_phase(enabled);
    if (d && !cdr_renderer_is_vulkan()) promotion_config();
    if (!d || !scene_color) return;
    int copy_depth = ui_depth_copy();
    if (cdr_renderer_is_vulkan()) {
        if (enabled && !scene_phase && !scene_promoted) {
            scene_phase = -1;
            uint32_t sr[4] = {0, 0, scene_color->width, scene_color->height};
            uint32_t dr[4] = {0, 0, d->backbuffer->width, d->backbuffer->height};
            int promoted = cdr_vk_promote_ui(scene_color, scene_depth, d->backbuffer, d->auto_depth, sr, dr, copy_depth);
            if (promoted < 0) {
                scene_phase = 0;
                publish_ui_scale(d);
                return;
            }
            if (!promoted) {
                if (!cdr_vk_blit(scene_color, sr, d->backbuffer, dr, 2)) {
                    scene_phase = 0;
                    publish_ui_scale(d);
                    return;
                }
                if (d->auto_depth && !cdr_vk_promote_depth(scene_depth, sr, d->auto_depth, dr, copy_depth))
                    clear_ui_depth(d);
            }
            scene_phase = 1;
            scene_promoted = 1;
        } else if (enabled) scene_phase = 1;
        else scene_phase = 0;
        publish_ui_scale(d);
        return;
    }
    if (enabled && !scene_phase && !scene_promoted) {
        scene_phase = -1;
        uint32_t sr[4] = {0, 0, scene_color->width, scene_color->height};
        uint32_t dr[4] = {0, 0, d->backbuffer->width, d->backbuffer->height};
        int full_ui = d->rt[0] == d->backbuffer && d->ds == d->auto_depth &&
            !d->rt[1] && !d->rt[2] && !d->rt[3] &&
            (!d->auto_depth || (d->auto_depth->width == dr[2] && d->auto_depth->height == dr[3])) &&
            (!scene_depth || (scene_depth->width == sr[2] && scene_depth->height == sr[3]));
        promotion_discard = full_ui;
        int fused = copy_depth && !fsr1_enabled && promotion_fused(d);
        if (!fused) {
            if (full_ui) {
                d->fbo_dirty = 1;
                d3d_gl_bind_targets(d);
                promotion_invalidate(GL_FRAMEBUFFER, 1, !copy_depth || scene_depth ? d->auto_depth : NULL);
            }
            if (!fsr1_upscale(scene_color, d->backbuffer))
                d3d_gl_blit(scene_color, sr, d->backbuffer, dr, 2);
            if (d->auto_depth) {
                if (!copy_depth || (scene_depth && scene_depth->msrtt)) clear_ui_depth(d);
                else if (scene_depth) d3d_gl_blit(scene_depth, sr, d->auto_depth, dr, 1);
            }
            d->fbo_dirty = 1;
        }
        promotion_discard = 0;
        scene_phase = 1;
        scene_promoted = 1;
    } else if (enabled) scene_phase = 1;
    else scene_phase = 0;
    publish_ui_scale(d);
}

static void run_ui_pass(void *args) { gl_ui_pass(*(const int *)args); }

void d3d_gl_ui_pass(int enabled)
{
    if (d3d_rt_executing()) { gl_ui_pass(enabled); return; }
    if (!g_d3d_device) return;
    d3d_rt_sync_state(g_d3d_device);
    d3d_rt_call(run_ui_pass, &enabled, sizeof enabled);
}

static void scene_destroy(void)
{
    multisample_written(scene_color);
    multisample_written(scene_depth);
    d3d_surface_free_gpu(scene_color);
    d3d_surface_free_gpu(scene_depth);
    scene_color = scene_depth = NULL;
    scene_phase = scene_promoted = 0;
}

static void gl_resize_scene(uint32_t percent)
{
    d3d_device *d = RDEV;
    scene_destroy();
    if (cdr_renderer_is_vulkan()) {
        const char *upscaler = getenv("CRASHDAY_UPSCALER");
        atomic_store_explicit(&fsr1_status, upscaler && !strcmp(upscaler, "fsr1") ? -1 : 0, memory_order_release);
        if (percent == 100 || !d || !d->backbuffer) { cdr_vk_configure_ui(d, NULL, percent); publish_ui_scale(d); return; }
        uint32_t scene_samples = d->backbuffer->multisample;
        scene_color = d3d_surface_create_gpu(d, d->backbuffer->width * percent / 100,
            d->backbuffer->height * percent / 100, d->backbuffer->format, D3DUSAGE_RENDERTARGET, D3DPOOL_DEFAULT, scene_samples);
        if (!scene_color) void_fatal("Cannot allocate the scaled 3D render target");
        if (d->auto_depth)
            scene_depth = d3d_surface_create_gpu(d, scene_color->width, scene_color->height,
                d->auto_depth->format, D3DUSAGE_DEPTHSTENCIL | (ui_depth_copy() ? CDR_VK_DEPTH_SOURCE_USAGE : 0),
                D3DPOOL_DEFAULT, scene_samples);
        if (d->auto_depth && !scene_depth) void_fatal("Cannot allocate the scaled 3D depth buffer");
        cdr_vk_configure_ui(d, scene_color, percent);
        publish_ui_scale(d);
        void_log("[vk] 3D target %ux%u, UI backbuffer %ux%u", scene_color->width, scene_color->height,
            d->backbuffer->width, d->backbuffer->height);
        return;
    }
    if (percent <= 100) fsr1_init();
    else { fsr1_enabled = 0; atomic_store_explicit(&fsr1_status, 0, memory_order_release); }
    if ((percent == 100 && !fsr1_enabled) || !d->backbuffer) { publish_ui_scale(d); return; }
    uint32_t scene_samples = d->backbuffer->multisample;
    if (fsr1_enabled && !scene_samples) {
        for (uint32_t samples = 4; samples >= 2; samples /= 2)
            if (d3d_gl_supports_samples(d->backbuffer->format, samples) &&
                (!d->auto_depth || d3d_gl_supports_samples(d->auto_depth->format, samples))) { scene_samples = samples; break; }
        if (!scene_samples) { fsr1_enabled = 0; atomic_store_explicit(&fsr1_status, -1, memory_order_release); }
    }
    scene_color = d3d_surface_create_gpu(d, d->backbuffer->width * percent / 100,
        d->backbuffer->height * percent / 100, d->backbuffer->format, D3DUSAGE_RENDERTARGET
#ifdef D3DUSAGE_RESOLVE_ONLY
            | (d->backbuffer->resolve_only && !ui_depth_copy() ? D3DUSAGE_RESOLVE_ONLY : 0)
#endif
            , D3DPOOL_DEFAULT, scene_samples);
    if (!scene_color) void_fatal("Cannot allocate the scaled 3D render target");
    if (d->auto_depth)
        scene_depth = d3d_surface_create_gpu(d, scene_color->width, scene_color->height,
            d->auto_depth->format, D3DUSAGE_DEPTHSTENCIL
#ifdef D3DUSAGE_RESOLVE_ONLY
            | (d->auto_depth->resolve_only && !ui_depth_copy() ? D3DUSAGE_RESOLVE_ONLY : 0)
#endif
            , D3DPOOL_DEFAULT, scene_samples);
    if (d->auto_depth && !scene_depth) void_fatal("Cannot allocate the scaled 3D depth buffer");
    d->fbo_dirty = 1;
    raster_state_valid = 0;
    publish_ui_scale(d);
    void_log("[gl] 3D target %ux%u, UI backbuffer %ux%u", scene_color->width, scene_color->height,
        d->backbuffer->width, d->backbuffer->height);
}

static void run_resize_scene(void *args) { gl_resize_scene(*(const uint32_t *)args); }

void d3d_gl_resize_scene(d3d_device *d)
{
    d3d_rt_sync_state(d);
    const char *text = getenv("CRASHDAY_RENDER_SCALE");
    char *end;
    unsigned percent = text && *text ? (unsigned)strtoul(text, &end, 10) : 100;
    if (!text || !*text || *end || percent < 25 || percent > 200) percent = 100;
    d3d_rt_sync(run_resize_scene, &percent);
}

static void run_scene_dimensions(void *args)
{
    uint32_t *out = (uint32_t *)args;
    const d3d_surface *s = scene_color ? scene_color : RDEV->backbuffer;
    out[0] = s ? s->width : 0;
    out[1] = s ? s->height : 0;
}

void d3d_gl_scene_dimensions(d3d_device *d, uint32_t out[2])
{
    (void)d;
    d3d_rt_sync(run_scene_dimensions, out);
}

/* glCheckFramebufferStatus of the draw framebuffer, asked once per set of attachment names, formats and sizes. */
static GLenum target_status(const gl_targets *targets, const d3d_surface *depth)
{
    lean_target_key key;
    uint32_t *w = key.word, hash = 2166136261u;
    int known = gl_lean;
    *w++ = fb_depth_point + 1u;          /* never 0, so an empty entry matches nothing */
    for (int i = 0; i < 5; ++i) {
        const d3d_surface *s = i < 4 ? targets->color[i] : depth;
        const fb_attachment *a = i < 4 ? &fb_color[i] : &fb_depth;
        if (s && s->msrtt) known = 0;    /* an implicit multisample target can fail late and falls back then */
        *w++ = a->tex; *w++ = a->target; *w++ = (uint32_t)a->level; *w++ = (uint32_t)a->layer; *w++ = (uint32_t)a->samples;
        *w++ = s && s->fmt ? s->fmt->internal : 0;
        *w++ = s ? s->width : i == 4 ? fb_depth_w : 0;
        *w++ = s ? s->height : i == 4 ? fb_depth_h : 0;
    }
    if (!known) return glCheckFramebufferStatus(GL_FRAMEBUFFER);
    for (int i = 0; i < 41; ++i) hash = (hash ^ key.word[i]) * 16777619u;
    lean_target_key *held = &lean_complete[(hash ^ hash >> 16) & 31u];
    if (!memcmp(held, &key, sizeof key)) return GL_FRAMEBUFFER_COMPLETE;
    GLenum status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
    if (status == GL_FRAMEBUFFER_COMPLETE) *held = key;
    return status;
}

static int fb_ring_count(void)
{
    if (fb_ring_size < 0) {
        const char *text = getenv("SS_GLES_FBO_RING");
        const char *gpu = (const char *)glGetString(GL_RENDERER);
        fb_ring_size = text && *text ? atoi(text) : gpu && strstr(gpu, "Mali") ? 2 : 1;
        if (fb_ring_size < 1) fb_ring_size = 1;
        if (fb_ring_size > FB_RING) fb_ring_size = FB_RING;
        void_log("[gl] framebuffer ring %d", fb_ring_size);
    }
    return fb_ring_size;
}

/* A pass on other colour targets begins: take the next object. The bound one
 * gives its attachments up first. That ends its pass here, as a change of the
 * attachments does without a ring: a clear that is still pending in an object
 * would otherwise land after writes that came later through another object
 * (Mali-G76 r26p0, see d3d_gl_blit), and a texture that is deleted while an
 * object holds it would live on there. */
static void fb_ring_next(int count)
{
    fb_attachment none = attachment_of(NULL);
    for (int i = 0; i < 4; ++i) if (fb_color[i].tex) put_attachment(GL_COLOR_ATTACHMENT0 + (GLenum)i, none);
    if (fb_depth_point == FB_UNKNOWN) {
        put_attachment(GL_DEPTH_STENCIL_ATTACHMENT, none);
        put_attachment(GL_DEPTH_ATTACHMENT, none);
    } else if (fb_depth_point) put_attachment(fb_depth_point, none);
    fb_object *o = &fb_ring[fb_ring_at];
    o->name = fbo;
    memcpy(o->bufs, fb_bufs, sizeof fb_bufs);
    o->buf_count = fb_buf_count;
    fb_ring_at = (fb_ring_at + 1) % count;
    o = &fb_ring[fb_ring_at];
    if (!o->name) { glGenFramebuffers(1, &o->name); o->buf_count = -1; }
    fbo = o->name;
    memcpy(fb_bufs, o->bufs, sizeof fb_bufs);
    fb_buf_count = o->buf_count;
    for (int i = 0; i < 4; ++i) fb_color[i] = none;
    fb_depth = none;
    fb_depth_point = 0;
    fb_depth_w = fb_depth_h = 0;
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
}

static int fb_keeps(void)
{
    if (fb_keep_mode < 0) {
        const char *text = getenv("SS_GLES_FBO_KEEP");
        const char *gpu = (const char *)glGetString(GL_RENDERER);
        fb_keep_mode = text && *text ? atoi(text) != 0 : gpu && strstr(gpu, "PowerVR") != NULL;
        void_log("[gl] framebuffer objects kept: %d", fb_keep_mode);
    }
    return fb_keep_mode;
}

/* A deleted texture lives on in the objects that hold it, so those go too. */
static void fb_keep_forget(GLuint tex)
{
    if (fb_keep_mode <= 0) return;
    for (int i = 0; i < FB_KEEP; ++i) {
        fb_kept *k = &fb_keep[i];
        if (!k->name || i == fb_keep_at) continue;
        if (k->color[0].tex != tex && k->color[1].tex != tex && k->color[2].tex != tex && k->color[3].tex != tex &&
            k->depth.tex != tex) continue;
        glDeleteFramebuffers(1, &k->name);
        memset(k, 0, sizeof *k);
        ++fb_keep_dropped;
    }
}

/* Binds the object that has these colour targets and this depth surface, else
 * the empty or the oldest one; the caller attaches what is missing. Without a
 * depth surface an object with none is preferred, but any will do. */
static void fb_keep_take(const fb_attachment *want, fb_attachment z, GLenum point)
{
    fb_kept *k = &fb_keep[fb_keep_at];
    k->name = fbo;
    memcpy(k->bufs, fb_bufs, sizeof fb_bufs);
    k->buf_count = fb_buf_count;
    memcpy(k->color, fb_color, sizeof fb_color);
    k->depth = fb_depth;
    k->depth_point = fb_depth_point;
    k->depth_w = fb_depth_w;
    k->depth_h = fb_depth_h;
    k->used = ++fb_keep_clock;
    int best = -1, oldest = 0, any = -1;
    uint64_t oldest_used = UINT64_MAX;
    for (int i = 0; i < FB_KEEP && best < 0; ++i) {
        k = &fb_keep[i];
        /* Without a colour texture: new, or given up by release_draw_color. */
        int blank = k->buf_count < 0 && !k->color[0].tex && !k->color[1].tex && !k->color[2].tex && !k->color[3].tex;
        uint64_t used = !k->name ? 0 : blank ? 1 : k->used + 1;
        if (used < oldest_used) { oldest = i; oldest_used = used; }
        if (!k->name) continue;
        int same = 1;
        for (int c = 0; c < 4; ++c) same &= same_attachment(k->color[c], want[c]);
        if (!same) continue;
        if (k->depth_point == point && same_attachment(k->depth, z)) best = i;
        else if (!point && k->depth_point != FB_UNKNOWN) any = i;
    }
    if (best < 0) best = any >= 0 ? any : oldest;
    fb_keep_at = best;
    k = &fb_keep[best];
    if (!k->name) {
        glGenFramebuffers(1, &k->name);
        k->buf_count = -1;
        if ((++fb_keep_made & 255u) == 0)
            void_log("[gl] framebuffer objects: %llu made, %llu dropped with a texture",
                (unsigned long long)fb_keep_made, (unsigned long long)fb_keep_dropped);
    }
    fbo = k->name;
    memcpy(fb_bufs, k->bufs, sizeof fb_bufs);
    fb_buf_count = k->buf_count;
    memcpy(fb_color, k->color, sizeof fb_color);
    fb_depth = k->depth;
    fb_depth_point = k->depth_point;
    fb_depth_w = k->depth_w;
    fb_depth_h = k->depth_h;
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
}

/* A pass that starts without a depth surface (tone mapping, grading) gets the one that the same colour target went on with
 * the last time, so that the menu drawn over the graded picture stays in its pass; or none, so that the depth buffer of the
 * scene, which happens to be attached still, is not loaded for nothing. Option gles-pass-depth, 0: it stays attached. */
#define PASS_DEPTHS 64
static volatile int gles_pass_depth = -1;
static struct { const d3d_surface *color; d3d_surface *depth; } pass_depths[PASS_DEPTHS];
static int pass_depth_now = -1;           /* the entry of the pass at hand while it has had no depth surface */
static uint32_t pass_depth_next;

void d3d_gl_pass_depth_forget(const d3d_surface *s)
{
    for (int i = 0; i < PASS_DEPTHS; ++i) {
        if (pass_depths[i].color == s) { pass_depths[i].color = NULL; pass_depths[i].depth = NULL; if (pass_depth_now == i) pass_depth_now = -1; }
        if (pass_depths[i].depth == s) pass_depths[i].depth = NULL;
    }
}

/* moved: another colour target, a new pass. */
static d3d_surface *pass_depth_guess(const gl_targets *targets, int moved)
{
    d3d_surface *rt0 = targets->color[0], *guess = NULL;
    if (moved) {
        pass_depth_now = -1;
        if (targets->depth || !rt0) return NULL;
        for (int i = 0; i < PASS_DEPTHS && pass_depth_now < 0; ++i) if (pass_depths[i].color == rt0) pass_depth_now = i;
        if (pass_depth_now < 0) { pass_depth_now = (int)(pass_depth_next++ % PASS_DEPTHS); pass_depths[pass_depth_now].color = rt0; pass_depths[pass_depth_now].depth = NULL; }
        guess = pass_depths[pass_depth_now].depth;
        pass_depths[pass_depth_now].depth = NULL;              /* until the pass has one again */
    } else if (targets->depth && pass_depth_now >= 0) {
        pass_depths[pass_depth_now].depth = targets->depth;
        pass_depth_now = -1;
    }
    return guess && guess->width >= rt0->width && guess->height >= rt0->height && !guess->multisample && !rt0->multisample ? guess : NULL;
}

static void bind_draw_targets_mode(d3d_device *dev, const gl_targets *targets, int need_depth)
{
    if (!fbo) glGenFramebuffers(1, &fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    /* Shader encoding always writes linear storage, including MSAA and MRT. */
    int srgb = gles_srgb_legacy() && srgb_write_control && srgb_texture_view && dev->st.rs[194] != 0;
    int undersized = undersized_depth(targets);
    int drop_depth = undersized && !need_depth;
    if (!dev->fbo_dirty && fb_srgb == srgb && fb_depth_dropped == drop_depth) return;
    fb_srgb = srgb;
    fb_depth_dropped = drop_depth;
    if (undersized) {
        static unsigned logged;
        unsigned bit = drop_depth ? 1u : 2u;
        if (!(logged & bit)) {
            logged |= bit;
            if (drop_depth) void_log("[gl] undersized depth %ux%u for target %ux%u: dropped",
                targets->depth->width, targets->depth->height, targets->color[0]->width, targets->color[0]->height);
            else void_log("[gl] undersized depth %ux%u for target %ux%u: kept (z=%u stencil=%u)",
                targets->depth->width, targets->depth->height, targets->color[0]->width, targets->color[0]->height,
                dev->st.rs[7], dev->st.rs[52]);
        }
    }
    if (tracing(dev) && trace_rt != dev->rt[0]) {
        if (trace_rt) trace_dump(dev, trace_rt, "target done");
        trace_rt = dev->rt[0];
        void_log("[trace] target rt0 %p %ux%u fmt %u%s, rt1 %p, ds %p %ux%u fmt %u", (void *)dev->rt[0],
            dev->rt[0] ? dev->rt[0]->width : 0, dev->rt[0] ? dev->rt[0]->height : 0, dev->rt[0] ? dev->rt[0]->format : 0,
            dev->rt[0] == dev->backbuffer ? " (back buffer)" : "", (void *)dev->rt[1], (void *)dev->ds,
            dev->ds ? dev->ds->width : 0, dev->ds ? dev->ds->height : 0, dev->ds ? dev->ds->format : 0);
    }
    GLenum bufs[4];
    int last = 0, changed = 0, moved = 0;
    fb_attachment want[4];
    for (int i = 0; i < 4; ++i) {
        d3d_surface *s = targets->color[i];
        int usable = s && s->fmt && s->fmt->internal;
        fb_attachment a = attachment_of(usable ? s : NULL);
        if (srgb && usable && s->fmt->internal == GL_RGBA8 && !a.samples && a.target != GL_RENDERBUFFER && a.target != GL_TEXTURE_3D) {
            GLenum target = s->container ? s->container->target : GL_TEXTURE_2D;
            GLuint view = srgb_rgba_view(a.tex, target, s->container ? s->container->levels - TEX_RT(s->container)->rt_mip_skip : 1);
            if (view) a.tex = view;
        }
        want[i] = a;
        if (!same_attachment(a, fb_color[i])) moved = 1;
    }
    if (fb_keeps()) {
        d3d_surface *s = drop_depth ? NULL : targets->depth;
        fb_attachment held = attachment_of(s);
        GLenum at = s ? depth_attachment(s) : 0;
        if (moved || (s && (at != fb_depth_point || !same_attachment(held, fb_depth)))) {
            fb_keep_take(want, held, at);
            changed = 1;
        }
    }
    /* The depth surface that a colour-only pass keeps is the one of the pass before, also in another object. */
    fb_attachment kept = fb_depth;
    GLenum kept_point = fb_depth_point;
    uint32_t kept_w = fb_depth_w, kept_h = fb_depth_h;
    int ring = fb_keep_mode ? 1 : fb_ring_count();
    if (moved && ring > 1) fb_ring_next(ring);
    if (moved) changed = pass_opened = 1;
    for (int i = 0; i < 4; ++i) {
        d3d_surface *s = targets->color[i];
        int usable = s && s->fmt && s->fmt->internal;
        fb_attachment a = want[i];
        if (!same_attachment(a, fb_color[i])) {
            put_attachment(GL_COLOR_ATTACHMENT0 + (GLenum)i, a);
            fb_color[i] = a;
            changed = 1;
            if (moved) pass_opened = 1;
        }
        bufs[i] = usable ? GL_COLOR_ATTACHMENT0 + (GLenum)i : GL_NONE;
        if (usable) last = i + 1;
    }
    GLsizei count = last ? last : 1;
    if (count != fb_buf_count || memcmp(bufs, fb_bufs, sizeof(GLenum) * (size_t)count)) {
        glDrawBuffers(count, bufs);
        memcpy(fb_bufs, bufs, sizeof bufs);
        fb_buf_count = count;
    }
    /* GLES clips to the attachment intersection even with both tests off.
     * D3D9 colour-only work must retain the full target height and width. */
    d3d_surface *depth = drop_depth ? NULL : targets->depth;
    fb_attachment z = attachment_of(depth);
    GLenum point = depth ? depth_attachment(depth) : 0;
    d3d_surface *rt0 = targets->color[0];
    if (gles_pass_depth < 0) {
        const char *text = getenv("SS_GLES_PASS_DEPTH");
        gles_pass_depth = text && *text ? atoi(text) != 0 : 1;
        void_log("[gl] depth of colour passes: option %d", gles_pass_depth);
    }
    d3d_surface *guess = pass_depth_guess(targets, moved);
    if (gles_pass_depth && !fb_keep_mode && moved && !depth && !drop_depth && rt0 && !rt0->multisample) {
        if (guess) { z = attachment_of(guess); point = depth_attachment(guess); kept_w = guess->width; kept_h = guess->height; }
    } else if (!depth && !drop_depth && kept_point != FB_UNKNOWN && kept_point && kept.tex != FB_UNKNOWN && rt0 &&
        kept_w >= rt0->width && kept_h >= rt0->height && !rt0->multisample && !kept.samples) {
        /* No depth surface: keep the last one attached while it covers the
         * colour target. Depth and stencil tests and clears all check d->ds,
         * so it is neither read nor written; detaching it would end the
         * render pass at every NULL <-> surface toggle (the map toggles
         * between passes ~10 times a frame). */
        z = kept;
        point = kept_point;
    }
    if (point != fb_depth_point || !same_attachment(z, fb_depth)) {
        if (fb_depth_point == FB_UNKNOWN) {
            glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_TEXTURE_2D, 0, 0);
            glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, 0, 0);
        } else if (fb_depth_point && fb_depth_point != point) {
            glFramebufferTexture2D(GL_FRAMEBUFFER, fb_depth_point, GL_TEXTURE_2D, 0, 0);
        }
        if (point) put_attachment(point, z);
        if (tracing(dev)) void_log("[trace] depth attachment %u -> %u (ds %p)", fb_depth.tex, z.tex, (void *)dev->ds);
        fb_depth = z;
        fb_depth_point = point;
        if (depth) { fb_depth_w = depth->width; fb_depth_h = depth->height; }
        else if (!point) fb_depth_w = fb_depth_h = 0;
        else { fb_depth_w = kept_w; fb_depth_h = kept_h; }
        changed = 1;
    }
    GLenum status = changed ? target_status(targets, depth) : GL_FRAMEBUFFER_COMPLETE;
    if (status != GL_FRAMEBUFFER_COMPLETE) {
#ifdef D3DUSAGE_RESOLVE_ONLY
        int implicit = 0;
        for (int i = 0; i < 4; ++i) if (targets->color[i] && targets->color[i]->msrtt) implicit = 1;
        if (depth && depth->msrtt) implicit = 1;
        if (implicit) {
            /* Consume the failed-FBO error before allocating replacement storage. */
            while (glGetError() != GL_NO_ERROR) {}
            int replaced = msrtt_fallback(depth);
            for (int i = 0; i < 4; ++i) replaced |= msrtt_fallback(targets->color[i]);
            if (replaced) {
                dev->fbo_dirty = 1;
                bind_draw_targets_mode(dev, targets, need_depth);
                return;
            }
        }
#endif
        static int warned;
        if (warned++ < 20)
            void_log("[gl] framebuffer incomplete %04X: rt0 %ux%u fmt %u, ds %ux%u fmt %u", status,
                dev->rt[0] ? dev->rt[0]->width : 0, dev->rt[0] ? dev->rt[0]->height : 0, dev->rt[0] ? dev->rt[0]->format : 0,
                dev->ds ? dev->ds->width : 0, dev->ds ? dev->ds->height : 0, dev->ds ? dev->ds->format : 0);
    }
    dev->fbo_dirty = 0;
}

static void bind_draw_targets(d3d_device *dev, const gl_targets *targets)
{
    bind_draw_targets_mode(dev, targets, dev->st.rs[7] || dev->st.rs[52]);
}

void d3d_gl_bind_targets(d3d_device *dev)
{
    gl_targets targets = draw_targets(dev);
    bind_draw_targets(dev, &targets);
}

/* ---- passes that open on old content ----
 * A tiling GPU reads a target back into tile memory when a pass opens on it
 * without a clear. The game never clears its G-buffer colours, nor the targets
 * its full-screen passes cover completely, so every frame reloaded about 20 MB
 * that nothing reads (800x600). The sum of these bits is the option
 * gles-pass-opt:
 *   1  clear the G-buffer colours with the first full depth clear of a frame
 *   2  drop the old content under known full-screen overwrites and full blits
 *   4  show the source of the frame's last full copy instead of making it
 *   8  diagnosis: magenta instead of 1 and 2, uncovered pixels show up */
enum { PASS_NONE = 1, PASS_COVERS = 2, PASS_NO_ALPHA = 4, PASS_READS_DEPTH = 8, PASS_BLUR16 = 16, PASS_QUAD = 32,
    PASS_COMPOSITE = 64, PASS_TONE = 128, PASS_GRADE = 256, PASS_HUD = 512, PASS_LIGHT_QUAD = 1024,
    PASS_QUAD_PAIRS = 2048, PASS_QUAD_GRADE = 4096, PASS_QUAD_HUD = 8192, PASS_BLUR = 16384,
    PASS_LISTED = 1 << 20, PASS_SUN = 1 << 21, PASS_LAMP = 1 << 22 };
static int gles_pass_opt = -1;
static int pass_opened;            /* new colour targets, nothing drawn yet */
static uint32_t gbuffer_frame;     /* frame + 1 whose G-buffer was cleared or drawn */

static int pass_opt(void)
{
    if (gles_pass_opt < 0) {
        const char *text = getenv("SS_GLES_PASS_OPT");
        gles_pass_opt = text && *text ? atoi(text) & 15 : 7;
        void_log("[gl] pass options %d", gles_pass_opt);
    }
    return gles_pass_opt;
}

/* The deferred lighting with other sets of features (fog, the sun's shadow map, light from the sky) than the two that pass_kind
 * names: these too cover the whole target, read their depth buffer once and write back what they have read. */
static const uint32_t light_sun_shaders[] = {       /* with the sun's shadow map: graphics quality 1 and more */
    0x0366C83C, 0x087B9E76, 0x2B9978D4, 0x2F2F8839, 0x706D9875, 0x7B3DC58E,
    0x7BAFA7F7, 0xB3FAB0AE, 0xBB70E74C, 0xDA081243, 0xFC87127D, 0xFE67F4EA };
static const uint32_t light_shaders[] = {
    0x1EC0E3DE, 0x3CDC09B3, 0x582FAFF2, 0x69D738F4, 0x725F7099, 0x83AB8A25,
    0xA5FA2BB5, 0xD3DC7A95, 0xE31A2B75 };
static int light_listed(void);              /* d3d9_gllight.inc, option gles-light-list */

/* Pixel shaders of the game that cover their whole target, by bytecode. */
static uint32_t pass_kind(d3d_shader *ps)
{
    if (!ps) return PASS_NONE;
    if (!ps->pass_kind) switch (shader_tag(ps)) {
    case 0xE2A98E94: ps->pass_kind = PASS_COVERS | PASS_READS_DEPTH; break;  /* deferred lighting, reads its depth buffer */
    case 0xABB5073E: ps->pass_kind = PASS_COVERS | PASS_READS_DEPTH; break;  /* the same of the front end, without shadows */
    case 0xAF024BDB: ps->pass_kind = PASS_COVERS; break;                    /* depth and colour at 600x360 */
    case 0x92C592AF: ps->pass_kind = PASS_COVERS | PASS_COMPOSITE; break;   /* HDR composite */
    case 0x222C19CE: ps->pass_kind = PASS_COVERS | PASS_TONE; break;        /* tone map */
    case 0x496CBF1F: ps->pass_kind = PASS_COVERS | PASS_NO_ALPHA | PASS_GRADE; break;    /* final colour, writes RGB only */
    case 0x51DD4704: ps->pass_kind = PASS_HUD; break;                       /* the HUD texture over the final picture */
    case 0x51940210: ps->pass_kind = PASS_BLUR; break;                      /* motion blur, reads the number of the object from alpha */
    case 0x6B499F88: ps->pass_kind = PASS_BLUR16; break;                    /* 13 taps of the 16x16 exposure picture */
    case 0xD48077CD: ps->pass_kind = PASS_QUAD; break;                      /* vertex shader: position and one texture coordinate */
    case 0xE845A7F5: ps->pass_kind = PASS_QUAD_PAIRS; break;                /* vertex shader of the tone map: two texture coordinates */
    case 0xBDC6E85C: ps->pass_kind = PASS_QUAD_GRADE; break;                /* vertex shader of the grading: one, handed on twice */
    case 0xDD060D68: ps->pass_kind = PASS_QUAD_HUD; break;                  /* vertex shader of the HUD picture: a matrix, no textures */
    case 0x2E50C5D6: ps->pass_kind = PASS_LIGHT_QUAD; break;                /* vertex shader of the deferred lighting */
    case 0x10F322AF: ps->pass_kind = PASS_LAMP; break;                      /* a round lamp, d3d9_gllamps.inc */
    default:
        ps->pass_kind = PASS_NONE;
        for (unsigned i = 0; i < sizeof light_sun_shaders / 4; ++i) if (shader_tag(ps) == light_sun_shaders[i]) ps->pass_kind = PASS_LISTED | PASS_SUN;
        for (unsigned i = 0; i < sizeof light_shaders / 4; ++i) if (shader_tag(ps) == light_shaders[i]) ps->pass_kind = PASS_LISTED;
    }
    if (ps->pass_kind & PASS_LISTED) return ps->pass_kind | (light_listed() ? PASS_COVERS | PASS_READS_DEPTH : PASS_NONE);
    return ps->pass_kind;
}

static int covers_target(const d3d_device *d, const d3d_surface *s)
{
    const uint32_t *v = d->st.viewport;
    if (!s || v[0] || v[1] || v[2] < s->width || v[3] < s->height) return 0;
    return !d->st.rs[174] || ((int32_t)d->st.scissor[0] <= 0 && (int32_t)d->st.scissor[1] <= 0 &&
        (int32_t)d->st.scissor[2] >= (int32_t)s->width && (int32_t)d->st.scissor[3] >= (int32_t)s->height);
}

static void pass_paint(GLfloat r, GLfloat g, GLfloat b)
{
    glDisable(GL_SCISSOR_TEST);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glClearColor(r, g, b, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    raster_state_valid = 0;
}

/* First draw of a pass, before its state is applied. Returns the bits the draw needs later. */
static uint32_t pass_open(d3d_device *d, const gl_targets *t, d3d_shader *ps)
{
    int opt = pass_opt();
    uint32_t *rs = d->st.rs;
    pass_opened = 0;
    if (d->rt[1]) gbuffer_frame = d->frame + 1;
    if (!opt || !ps || d->rt[1] || !t->color[0] || t->color[0]->multisample) return 0;
    uint32_t kind = pass_kind(ps);
    if (!(kind & PASS_COVERS) || rs[27] || rs[15] || rs[52] || (rs[7] && rs[23] != 8) || !covers_target(d, t->color[0])) return 0;
    uint32_t result = 0;
    if ((opt & 2) && ((rs[168] & 15) == 15 || (kind & PASS_NO_ALPHA))) {
        if (opt & 8) pass_paint(1, 0, 1);
        else result |= PASS_COVERS | (kind & PASS_NO_ALPHA);
    }
    return result;
}

/* --------------------------------------------------------------- state */
static GLenum compare(uint32_t f)
{
    static const GLenum map[] = { GL_ALWAYS, GL_NEVER, GL_LESS, GL_EQUAL, GL_LEQUAL, GL_GREATER, GL_NOTEQUAL, GL_GEQUAL, GL_ALWAYS };
    return f < 9 ? map[f] : GL_ALWAYS;
}

static GLenum blend_factor(uint32_t b, int alpha)
{
    switch (b) {
    case 1: return GL_ZERO;
    case 2: return GL_ONE;
    case 3: return alpha ? GL_SRC_ALPHA : GL_SRC_COLOR;
    case 4: return alpha ? GL_ONE_MINUS_SRC_ALPHA : GL_ONE_MINUS_SRC_COLOR;
    case 5: return GL_SRC_ALPHA;
    case 6: return GL_ONE_MINUS_SRC_ALPHA;
    case 7: return GL_DST_ALPHA;
    case 8: return GL_ONE_MINUS_DST_ALPHA;
    case 9: return alpha ? GL_DST_ALPHA : GL_DST_COLOR;
    case 10: return alpha ? GL_ONE_MINUS_DST_ALPHA : GL_ONE_MINUS_DST_COLOR;
    case 11: return GL_SRC_ALPHA_SATURATE;
    case 14: return alpha ? GL_CONSTANT_ALPHA : GL_CONSTANT_COLOR;
    case 15: return alpha ? GL_ONE_MINUS_CONSTANT_ALPHA : GL_ONE_MINUS_CONSTANT_COLOR;
    default: return GL_ONE;
    }
}

static GLenum blend_op(uint32_t op)
{
    switch (op) {
    case 2: return GL_FUNC_SUBTRACT;
    case 3: return GL_FUNC_REVERSE_SUBTRACT;
    case 4: return GL_MIN;
    case 5: return GL_MAX;
    default: return GL_FUNC_ADD;
    }
}

static GLenum stencil_op(uint32_t op)
{
    static const GLenum map[] = { GL_KEEP, GL_KEEP, GL_ZERO, GL_REPLACE, GL_INCR, GL_DECR, GL_INVERT, GL_INCR_WRAP, GL_DECR_WRAP };
    return op < 9 ? map[op] : GL_KEEP;
}

static float u2f(uint32_t u) { float f; memcpy(&f, &u, 4); return f; }

typedef struct {
    int depth_test, depth_write, blend, cull, stencil, scissor, offset, srgb;
    GLenum depth_func, cull_face, blend_factors[4], blend_ops[2];
    uint32_t blend_color, stencil_mask, color_mask[4];
    struct { GLenum func; GLint ref; GLuint mask; } stencil_func[2];
    GLenum stencil_ops[2][3];
    uint32_t viewport[4];
    GLint scissor_box[4];
    GLfloat depth_range[2], polygon_offset[2];
} raster_state;
static raster_state raster_state_held;

static void set_capability(GLenum cap, int enabled)
{
    if (enabled) glEnable(cap);
    else glDisable(cap);
}

static void apply_draw_state(d3d_device *d, const d3d_surface *depth, const uint32_t viewport[4])
{
    const uint32_t *rs = d->st.rs;
    raster_state next = {
        .depth_test = rs[7] && depth, .depth_write = rs[14] != 0, .depth_func = compare(rs[23]),
        .blend = rs[27] != 0, .cull = rs[22] != 1, .cull_face = rs[22] == 2 ? GL_FRONT : GL_BACK,
        .stencil = rs[52] && depth && depth->fmt && depth->fmt->stencil, .scissor = rs[174] != 0,
        .color_mask = {rs[168] & 15, rs[190] & 15, rs[191] & 15, rs[192] & 15},
        .depth_range = {d->st.viewport_z[0], d->st.viewport_z[1]},
        .srgb = gles_srgb_legacy() && rs[194] != 0,
    };
    memcpy(next.viewport, viewport, sizeof next.viewport);
    float bias = u2f(rs[195]), slope = u2f(rs[175]);
    next.offset = bias != 0.0f || slope != 0.0f;
    next.polygon_offset[0] = slope;
    next.polygon_offset[1] = bias * ((depth && depth->fmt && depth->fmt->bits == 16) ? 65535.0f : 16777215.0f);

#define APPLY_RASTER(member, call) do { \
    if (!raster_state_valid || memcmp(&next.member, &raster_state_held.member, sizeof next.member)) { \
        call; \
        memcpy(&raster_state_held.member, &next.member, sizeof next.member); \
    } \
} while (0)
    APPLY_RASTER(depth_test, set_capability(GL_DEPTH_TEST, next.depth_test));
    if (srgb_write_control) APPLY_RASTER(srgb, set_capability(GL_FRAMEBUFFER_SRGB_EXT, next.srgb));
    APPLY_RASTER(depth_func, glDepthFunc(next.depth_func));
    APPLY_RASTER(depth_write, glDepthMask(next.depth_write ? GL_TRUE : GL_FALSE));
    APPLY_RASTER(blend, set_capability(GL_BLEND, next.blend));
    if (next.blend || !raster_state_valid) {
        uint32_t src = rs[19], dst = rs[20];
        if (src == 12) { src = 5; dst = 6; } else if (src == 13) { src = 6; dst = 5; }
        uint32_t asrc = src, adst = dst, aop = rs[171];
        if (rs[206]) {
            asrc = rs[207]; adst = rs[208]; aop = rs[209];
            if (asrc == 12) { asrc = 5; adst = 6; } else if (asrc == 13) { asrc = 6; adst = 5; }
        }
        next.blend_factors[0] = blend_factor(src, 0); next.blend_factors[1] = blend_factor(dst, 0);
        next.blend_factors[2] = blend_factor(asrc, 1); next.blend_factors[3] = blend_factor(adst, 1);
        next.blend_ops[0] = blend_op(rs[171]); next.blend_ops[1] = blend_op(aop);
        next.blend_color = rs[193];
        APPLY_RASTER(blend_factors, glBlendFuncSeparate(next.blend_factors[0], next.blend_factors[1],
            next.blend_factors[2], next.blend_factors[3]));
        APPLY_RASTER(blend_ops, glBlendEquationSeparate(next.blend_ops[0], next.blend_ops[1]));
        uint32_t bf = next.blend_color;
        APPLY_RASTER(blend_color, glBlendColor(((bf >> 16) & 255) / 255.0f, ((bf >> 8) & 255) / 255.0f,
            (bf & 255) / 255.0f, (bf >> 24) / 255.0f));
    }
    if (!raster_state_valid) glFrontFace(GL_CCW);
    APPLY_RASTER(cull, set_capability(GL_CULL_FACE, next.cull));
    if (next.cull || !raster_state_valid) APPLY_RASTER(cull_face, glCullFace(next.cull_face));
    APPLY_RASTER(stencil, set_capability(GL_STENCIL_TEST, next.stencil));
    if (next.stencil || !raster_state_valid) {
        for (int side = 0; side < 2; ++side) {
            int separate = side && rs[185];
            GLenum face = side ? GL_BACK : GL_FRONT;
            next.stencil_func[side].func = compare(rs[separate ? 189 : 56]);
            next.stencil_func[side].ref = (GLint)rs[57];
            next.stencil_func[side].mask = rs[58];
            for (int i = 0; i < 3; ++i) next.stencil_ops[side][i] = stencil_op(rs[(separate ? 186 : 53) + i]);
            APPLY_RASTER(stencil_func[side], glStencilFuncSeparate(face, next.stencil_func[side].func,
                next.stencil_func[side].ref, next.stencil_func[side].mask));
            APPLY_RASTER(stencil_ops[side], glStencilOpSeparate(face, next.stencil_ops[side][0],
                next.stencil_ops[side][1], next.stencil_ops[side][2]));
        }
        next.stencil_mask = rs[59];
        APPLY_RASTER(stencil_mask, glStencilMask(next.stencil_mask));
    }
    if (gl_lean && color_maski_fn) lean_draw_masks(next.color_mask, fb_buf_count);
    else for (int i = 0; i < (color_maski_fn ? 4 : 1); ++i) {
        uint32_t m = next.color_mask[i];
        if (color_maski_fn)
            APPLY_RASTER(color_mask[i], color_maski_fn((GLuint)i, (m & 1) != 0, (m & 2) != 0, (m & 4) != 0, (m & 8) != 0));
        else
            APPLY_RASTER(color_mask[i], glColorMask((m & 1) != 0, (m & 2) != 0, (m & 4) != 0, (m & 8) != 0));
    }
    APPLY_RASTER(scissor, set_capability(GL_SCISSOR_TEST, next.scissor));
    if (next.scissor || !raster_state_valid) {
        scissor_box(d, (int)d->st.scissor[0], (int)d->st.scissor[1], (int)d->st.scissor[2], (int)d->st.scissor[3], next.scissor_box);
        APPLY_RASTER(scissor_box, glScissor(next.scissor_box[0], next.scissor_box[1], next.scissor_box[2], next.scissor_box[3]));
    }
    APPLY_RASTER(offset, set_capability(GL_POLYGON_OFFSET_FILL, next.offset));
    if (next.offset || !raster_state_valid)
        APPLY_RASTER(polygon_offset, glPolygonOffset(next.polygon_offset[0], next.polygon_offset[1]));
    APPLY_RASTER(viewport, glViewport((GLint)viewport[0], (GLint)viewport[1], (GLsizei)viewport[2], (GLsizei)viewport[3]));
    APPLY_RASTER(depth_range, glDepthRangef(next.depth_range[0], next.depth_range[1]));
#undef APPLY_RASTER
    raster_state_valid = 1;
}

/* ------------------------------------------------------------- samplers */
typedef struct { uint32_t key[10]; GLuint sampler; } sampler_entry;
static sampler_entry sampler_cache[512];
static int sampler_count;
static unsigned sampler_next;
static uint16_t sampler_index[1024];   /* gl-lean: open addressing by key, entry number + 1 */

static GLenum address(uint32_t a)
{
    switch (a) {
    case 2: return GL_MIRRORED_REPEAT;
    case 3: return GL_CLAMP_TO_EDGE;
    case 4: return border_clamp_native ? GL_CLAMP_TO_BORDER_EXT : GL_CLAMP_TO_EDGE;
    case 5: return GL_MIRRORED_REPEAT;          /* MIRRORONCE: closest available */
    default: return GL_REPEAT;
    }
}

/* The index entry of a key, or the free one where it belongs. */
static uint32_t sampler_spot(const uint32_t key[10])
{
    uint32_t h = key[0] ^ key[1] << 3 ^ key[2] << 6 ^ key[4] << 9 ^ key[5] << 12 ^ key[6] << 15 ^ key[7] << 18 ^ key[8] << 23 ^
        key[9] << 28 ^ key[3] * 0x9E3779B1u;
    uint32_t at = h * 0x9E3779B1u >> 22;
    while (sampler_index[at] && memcmp(sampler_cache[sampler_index[at] - 1].key, key, 40)) at = (at + 1u) & 1023u;
    return at;
}

static GLuint sampler_for(const uint32_t *ss, int no_filter, uint32_t levels, uint32_t lod, uint32_t skip)
{
    uint32_t key[10] = { ss[1], ss[2], ss[3], ss[4], no_filter ? 1 : ss[5], no_filter ? 1 : ss[6],
        no_filter ? (ss[7] ? 1u : 0u) : ss[7], ss[10], ss[9] > lod ? ss[9] : lod, ss[11] != 0 };
    key[8] = key[8] > skip ? key[8] - skip : 0;
    (void)levels;
    if (gl_lean) {
        uint32_t at = sampler_spot(key);
        if (sampler_index[at]) return sampler_cache[sampler_index[at] - 1].sampler;
    } else for (int i = 0; i < sampler_count; ++i) if (!memcmp(sampler_cache[i].key, key, sizeof key)) return sampler_cache[i].sampler;
    int evicted = sampler_count == 512;
    int entry = sampler_count;
    if (entry == 512) {
        /* An earlier unit may already be bound for this draw. Deleting its
         * sampler would unbind it immediately, so evict an unbound entry.
         * There are only 32 units and 512 entries: one always exists. */
        int bound;
        do {
            entry = (int)(sampler_next++ % 512u);
            bound = 0;
            for (unsigned unit = 0; unit < 32; ++unit)
                if (unit_sampler[unit] == sampler_cache[entry].sampler) { bound = 1; break; }
        } while (bound);
        GLuint old = sampler_cache[entry].sampler;
        glDeleteSamplers(1, &old);
        for (unsigned unit = 0; unit < 32; ++unit)
            if (unit_sampler[unit] == old) unit_sampler[unit] = 0;
    } else ++sampler_count;
    GLuint s;
    glGenSamplers(1, &s);
    glSamplerParameteri(s, GL_TEXTURE_WRAP_S, (GLint)address(key[0]));
    glSamplerParameteri(s, GL_TEXTURE_WRAP_T, (GLint)address(key[1]));
    glSamplerParameteri(s, GL_TEXTURE_WRAP_R, (GLint)address(key[2]));
    uint32_t bc = key[3];
    GLfloat border[4] = { ((bc >> 16) & 255) / 255.0f, ((bc >> 8) & 255) / 255.0f, (bc & 255) / 255.0f, (bc >> 24) / 255.0f };
    if (border_clamp_native) glSamplerParameterfv(s, GL_TEXTURE_BORDER_COLOR_EXT, border);
    uint32_t mag = key[4], min = key[5], mip = key[6];
    glSamplerParameteri(s, GL_TEXTURE_MAG_FILTER, mag >= 2 ? GL_LINEAR : GL_NEAREST);
    GLenum minf;
    int linear = min >= 2;
    if (mip == 0) minf = linear ? GL_LINEAR : GL_NEAREST;
    else if (mip == 1) minf = linear ? GL_LINEAR_MIPMAP_NEAREST : GL_NEAREST_MIPMAP_NEAREST;
    else minf = linear ? GL_LINEAR_MIPMAP_LINEAR : GL_NEAREST_MIPMAP_LINEAR;
    glSamplerParameteri(s, GL_TEXTURE_MIN_FILTER, (GLint)minf);
    if (max_anisotropy > 1.0f) {
        float aniso = (min == 3 || mag == 3) ? (float)(key[7] ? key[7] : 1) : 1.0f;
        if (aniso > max_anisotropy) aniso = max_anisotropy;
        glSamplerParameterf(s, GL_TEXTURE_MAX_ANISOTROPY_EXT, aniso);
    }
    glSamplerParameterf(s, GL_TEXTURE_MIN_LOD, (float)key[8]);
    if (srgb_decode) glSamplerParameteri(s, GL_TEXTURE_SRGB_DECODE_EXT, key[9] ? GL_DECODE_EXT : GL_SKIP_DECODE_EXT);
    memcpy(sampler_cache[entry].key, key, sizeof key);
    sampler_cache[entry].sampler = s;
    if (gl_lean) {
        if (evicted) memset(sampler_index, 0, sizeof sampler_index);
        for (int i = evicted ? 0 : entry; i < (evicted ? 512 : entry + 1); ++i)
            sampler_index[sampler_spot(sampler_cache[i].key)] = (uint16_t)(i + 1);
    }
    return s;
}

/* What each texture unit and vertex attribute holds, so a draw only sends GL
 * the bindings that changed: Mali revalidates at the draw for every binding
 * call, changed or not. Texture uploads bind on a unit of their own
 * (d3d_gl_upload_unit); deleted textures and buffers are forgotten. */

static void activate_unit(GLuint unit)
{
    if ((int)unit == active_unit) return;
    glActiveTexture(GL_TEXTURE0 + unit);
    active_unit = (int)unit;
}

void d3d_gl_upload_unit(void) { activate_unit(upload_unit); }

void d3d_gl_forget_buffer(GLuint buffer)
{
    int held = elem_buffer == buffer;
    for (int i = 0; i < 16; ++i) if (attr_cache[i].buffer == buffer) { attr_cache[i].buffer = FB_UNKNOWN; held = 1; }
    if (elem_buffer == buffer) elem_buffer = FB_UNKNOWN;
    lean_forget_buffer(buffer);
    /* The delete that follows takes the buffer out of the bound vertex array object only. */
    if (gl_lean && held && vao) glBindVertexArray(vao);
}

/* `held`, when given, keeps the draw targets over the textures of one draw (`ready`: filled in). */
static int srgb_pixel_decode(d3d_device *d, d3d_texture *t, gl_targets *held, int *ready)
{
    if (!srgb_pixel_binding(t).hardware_decode) return 1;
    /* Feedback snapshots use linear storage. Select software conversion up
     * front, independent of whether a view can be created for the snapshot. */
    if (t->target == GL_TEXTURE_2D && t->levels == 1) {
        gl_targets own, *targets = held ? held : &own;
        if (!held || !*ready) *targets = draw_targets(d);
        if (held) *ready = 1;
        for (unsigned i = 0; i < 4; ++i) {
            d3d_surface *s = targets->color[i];
            if (s && s->container == t && !s->multisample && !s->level && s->fmt && !s->fmt->depth) return 1;
        }
    }
    return 0;
}

static GLuint scene_at;                    /* d3d9_gllight.inc: the HDR scene, while its format is watched or changed */
static void scene_before_read(d3d_device *d);
extern void d3d_palette_draw(d3d_texture *t, int slot, const float *packed);
extern void d3d_palette_mesh(d3d_device *d, uint64_t shader, uint32_t first, uint32_t last, int supported);
extern const void *d3d_debris_indices(d3d_device *d, uint64_t shader, uint32_t samplers,
    uint32_t base, uint32_t start, uint32_t count, uint32_t first, uint32_t last, const uint32_t *sparse);
extern void d3d_palette_present(uint32_t frame);
static void bind_texture(d3d_device *d, int slot, GLuint unit)
{
    d3d_texture *t = (d3d_texture *)d->st.textures[slot];
    if (!t || !t->gl) {
        if (unit_tex[unit]) {
            activate_unit(unit);
            glBindTexture(GL_TEXTURE_2D, 0);
            glBindTexture(GL_TEXTURE_CUBE_MAP, 0);
            glBindTexture(GL_TEXTURE_3D, 0);
            unit_tex[unit] = 0;
        }
        unit_storage[unit] = 0;
        return;
    }
    if (slot >= 16) d3d_palette_draw(t, slot, d->st.vs_f[40]);
    if (t->mips_dirty) d3d_generate_mips(t);
    if (scene_at && t->gl == scene_at) scene_before_read(d);
    unit_storage[unit] = t->gl;
    GLuint texture = t->gl;
    if (d->st.ss[slot][11]) {
        if (slot < 16 && !gles_srgb_legacy()) {
            if (srgb_read_format(t->format)) texture = srgb_pixel_binding(t).texture;
        } else {
            srgb_compressed_override(t);
            GLuint view = srgb_texture_storage_view(t);
            if (view) texture = view;
        }
    }
    if (unit_tex[unit] != texture || unit_target[unit] != t->target) {
        activate_unit(unit);
        glBindTexture(t->target, texture);
        unit_tex[unit] = texture;
        unit_target[unit] = t->target;
    }
    int no_filter = t->fmt->depth || (t->fmt->is_float && t->fmt->gl_bits / (t->fmt->format == GL_RED ? 1 : t->fmt->format == GL_RG ? 2 : 4) >= 32);
    /* back-on-air sampler method (xenophobentx, MIT), shared by native and lifted binds. */
    uint32_t boa_ss[14];
    memcpy(boa_ss, d->st.ss[slot], sizeof boa_ss);
    if (slot < 16 && d->st.ps && (pass_kind((d3d_shader *)d->st.ps) & PASS_BLUR) && ss_boa_get(BOA_BLUR) == 0)
        boa_ss[1] = boa_ss[2] = 3;
    int boa_aniso = ss_boa_get(BOA_ANISO);
    if (boa_aniso && t->target == GL_TEXTURE_2D) {
        if (boa_aniso == 1) {
            if (boa_ss[5] == 3) boa_ss[5] = 2;
            if (boa_ss[6] == 3) boa_ss[6] = 2;
            boa_ss[10] = 1;
        } else if (t->levels > 1 && boa_ss[5] >= 2 && boa_ss[6] >= 2 && boa_ss[7] >= 2) {
            boa_ss[5] = 2; boa_ss[6] = 3;
            boa_ss[10] = (uint32_t)fminf((float)boa_aniso, max_anisotropy);
        }
    }
    int vertex_palette = slot >= 16 && t->format == 116;
    if (t->levels < 2 || vertex_palette) {
        /* Matrix palettes always use exact level-zero texels. */
        uint32_t ss[14];
        memcpy(ss, boa_ss, sizeof ss);
        ss[7] = 0;
        if (vertex_palette) { ss[5] = ss[6] = 1; ss[9] = 0; }
        GLuint sampler = sampler_for(ss, no_filter, t->levels - TEX_RT(t)->rt_mip_skip,
            vertex_palette ? 0 : TEX_RT(t)->rt_lod, vertex_palette ? 0 : TEX_RT(t)->rt_mip_skip);
        if (unit_sampler[unit] != sampler) { glBindSampler(unit, sampler); unit_sampler[unit] = sampler; }
    } else {
        GLuint sampler = sampler_for(boa_ss, no_filter, t->levels - TEX_RT(t)->rt_mip_skip,
            TEX_RT(t)->rt_lod, TEX_RT(t)->rt_mip_skip);
        if (unit_sampler[unit] != sampler) { glBindSampler(unit, sampler); unit_sampler[unit] = sampler; }
    }
}

/* Resolve sampler use before touching storage or querying GL. Fixed-function
 * generation samples every enabled stage, stopping at COLOROP DISABLE. */
static uint32_t srgb_pixel_samplers(d3d_device *d)
{
    d3d_shader *ps = d->st.ps;
    uint32_t mask = 0;
    if (!ps) {
        for (unsigned s = 0; s < 8 && d->st.tss[s][1] != 1; ++s) mask |= 1u << s;
        return mask;
    }
    if (ps->samp_mask) return ps->samp_mask & 0xFFFFu;
    if (ps->lib) {
        for (unsigned i = 0; i < ps->lib->nsamp; ++i) {
            unsigned s = (unsigned)ps->lib->samp[i].index;
            if (s < 16) mask |= 1u << s;
        }
    } else if (ps->parse) {
        for (int i = 0; i < ps->parse->sampler_count; ++i) {
            unsigned s = (unsigned)ps->parse->samplers[i].index;
            if (s < 16) mask |= 1u << s;
        }
    } else return 0;                          /* not read yet */
    ps->samp_mask = SAMP_MASK_KNOWN | mask;
    return mask;
}

/* Where sRGB reads are decoded, for the program pack. The pixel shader does it for the samplers of the key (d3d_gl_srgb_key).
 * Render thread. */
enum { SRGB_READS_LEGACY, SRGB_READS_SHADER, SRGB_READS_MIXED, SRGB_READS_HARDWARE };
int d3d_gl_atc_ready(void);                 /* d3d9_resource.c */
int d3d_gl_srgb_reads(void)
{
    int views = srgb_texture_view != NULL, blocks = srgb_override && srgb_decode && srgb_s3tc;
    if (gles_srgb_legacy()) return SRGB_READS_LEGACY;                 /* the key is always 0 */
    if (!views && !blocks) return SRGB_READS_SHADER;                  /* Mali-G76: every texture */
    if (views && (blocks || (!d3d_gl_limits.s3tc_formats && !d3d_gl_atc_ready()))) return SRGB_READS_HARDWARE;
    return SRGB_READS_MIXED;               /* Adreno 650: RGBA8 storage through a view, ATC blocks in the shader */
}

/* Sampler s reads 0, 0, 0 whatever the coordinates: no texture, or the game's black texel for one that is missing. */
static int srgb_reads_black(const d3d_device *d, const d3d_texture *t, unsigned s)
{
    if (!t || !t->gl) return 1;
    return TEX_RT(t)->rt_black && TEX_RT(t)->rt_black == (1u << t->faces) - 1u && d->st.ss[s][1] != 4 && d->st.ss[s][2] != 4;
}

/* Bits 0..15: filtered pixel reads to decode; bits 16..19: MRTs to encode.
 * Called before selecting a program, using the same binding decision as above. */
static uint32_t light_key(const d3d_device *d);
static uint32_t moved_read(d3d_device *d);
static uint32_t sun_key(const d3d_device *d);
static uint32_t fade_key(const d3d_device *d);
static volatile int gles_blur = -1;       /* option gles-blur, d3d9_glblur.inc */
static uint32_t blur_key(const d3d_device *d)
{
    if (!d->st.ps || !(pass_kind((d3d_shader *)d->st.ps) & PASS_BLUR)) return 0;
    if (gles_blur < 0) {
        /* On where it was measured. Mali-G715: 1.7 to 2.1 of 11.5 million GPU cycles per frame less. Against the game's shader 0 to 10
         * pixels of a frame differ, most by up to 3 levels, 2 of them once by up to 7; the cause was not found. Mali-G76: 14 to 16 of
         * 42 to 61 million less, no pixel differs. */
        const char *text = getenv("SS_GLES_BLUR"), *gpu = (const char *)glGetString(GL_RENDERER);
        gles_blur = text && *text ? atoi(text) != 0 : gpu && (strstr(gpu, "Mali-G715") || strstr(gpu, "Mali-G76"));
        void_log("[blur] option %d", gles_blur);
    }
    return gles_blur ? 1u << 27 : 0;
}

uint32_t d3d_gl_srgb_key(d3d_device *d)
{
    if (gles_srgb_legacy()) return 0;
    uint32_t picture = d->st.ps ? pass_kind((d3d_shader *)d->st.ps) : 0;
    uint32_t key = ((picture & (PASS_TONE | PASS_GRADE)) && ss_boa_get(BOA_DEBAND) ? 1u << 20 : 0) | light_key(d) | sun_key(d) | moved_read(d) << 24 | fade_key(d) | blur_key(d);
    if (picture & PASS_GRADE) {
        if (ss_boa_get(BOA_AA)) key |= 1u << 21;
        if (ss_boa_get(BOA_SHARPEN)) key |= 1u << 23;
    }
    gl_targets targets;
    int ready = 0;
    if (d->st.rs[194]) {
        targets = draw_targets(d);
        ready = 1;
        for (unsigned i = 0; i < 4; ++i)
            if (targets.color[i] && srgb_unorm_rgb(targets.color[i]->format)) key |= 1u << (16 + i);
    }
    uint32_t samplers = srgb_pixel_samplers(d);
    const d3d_shader *ps = d->st.ps;
    uint32_t usual = ps && ps->same ? ps->same->srgb_usual : 0;
    for (unsigned s = 0; s < 16; ++s) if (samplers & (1u << s)) {
        d3d_texture *t = d->st.textures[s];
        /* Decoding turns 0 into 0: take the variant that the shader's other draws have. */
        if (usual && srgb_reads_black(d, t, s)) { key |= usual & 1u << s; continue; }
        if (d->st.ss[s][11] && t && t->gl && srgb_read_format(t->format) &&
            srgb_pixel_decode(d, t, &targets, &ready)) key |= 1u << s;
    }
    return key;
}

/* Dedicated CPU-only capture; the general render trace performs readbacks. */
static unsigned depth_trace_requested;
static unsigned depth_trace_remaining, depth_trace_samples, depth_trace_hits;
static uint64_t depth_trace_draws, depth_trace_null, depth_trace_retained, depth_trace_aliases;
static uint64_t audit_srgb_reads, audit_srgb_writes, audit_clip_draws, audit_color_aliases;
static unsigned audit_records;
static unsigned audit_write_records, audit_alias_records, audit_sample_records;
static uint64_t audit_depth_repairs, audit_color_repairs, audit_post_depth_aliases, audit_post_color_aliases;

void d3d_request_depth_trace(void)
{
    __atomic_store_n(&depth_trace_requested, 1u, __ATOMIC_RELAXED);
}

static uint32_t retained_depth_sampler_mask(d3d_device *d, uint32_t ps, uint32_t vs)
{
    if (d->ds || !fb_depth_point || fb_depth_point == FB_UNKNOWN || !fb_depth.tex || fb_depth.tex == FB_UNKNOWN) return 0;
    uint32_t hits = 0;
    for (unsigned slot = 0; slot < 20; ++slot) {
        if (slot < 16 ? !(ps & (1u << slot)) : !(vs & (1u << (slot - 16)))) continue;
        d3d_texture *t = (d3d_texture *)d->st.textures[slot];
        if (t && t->gl && t->gl == fb_depth.tex) hits |= 1u << slot;
    }
    return hits;
}

static void depth_trace_draw(d3d_device *d, uint32_t ps, uint32_t vs, uint32_t vertex, uint32_t pixel)
{
    if (!depth_trace_remaining) return;
    ++depth_trace_draws;
    /* Metadata only: use shader reflection so stale bound slots do not count
     * as consumers. Runs only during the explicit 120-frame depth trace. */
    uint32_t color_hits = 0, srgb_slots = 0;
    for (unsigned slot = 0; slot < 20; ++slot) {
        if (slot < 16 ? !(ps & (1u << slot)) : !(vs & (1u << (slot - 16)))) continue;
        d3d_texture *t = (d3d_texture *)d->st.textures[slot];
        if (!t || !t->gl) continue;
        if (d->st.ss[slot][11]) srgb_slots |= 1u << slot;
        for (unsigned rt = 0; rt < 4; ++rt)
            if (fb_color[rt].tex && fb_color[rt].tex != FB_UNKNOWN && fb_color[rt].tex == t->gl)
                color_hits |= 1u << slot;
    }
    audit_srgb_reads += srgb_slots != 0;
    audit_srgb_writes += d->st.rs[194] != 0;
    audit_clip_draws += d->st.rs[152] != 0;
    audit_color_aliases += color_hits != 0;
    if ((color_hits || srgb_slots || d->st.rs[194] || d->st.rs[152]) && audit_records < 16) {
        ++audit_records;
        void_log("[gles-audit] frame=%u draw=%llu shaders=%08X/%08X srgbRead=%X srgbWrite=%u clip=%X colorAlias=%X rt=%u/%ux%u fmt=%u",
            d->frame, (unsigned long long)draw_calls, vertex, pixel, srgb_slots, d->st.rs[194], d->st.rs[152], color_hits,
            fb_color[0].tex, d->rt[0] ? d->rt[0]->width : 0, d->rt[0] ? d->rt[0]->height : 0,
            d->rt[0] ? d->rt[0]->format : 0);
    }
    if (d->st.rs[194] && audit_write_records++ < 2)
        void_log("[gles-audit] write frame=%u shaders=%08X/%08X rt=%u/%ux%u fmt=%u blend=%u",
            d->frame, vertex, pixel, fb_color[0].tex, d->rt[0] ? d->rt[0]->width : 0,
            d->rt[0] ? d->rt[0]->height : 0, d->rt[0] ? d->rt[0]->format : 0, d->st.rs[27]);
    if (color_hits && audit_alias_records++ < 4)
        void_log("[gles-audit] feedback frame=%u shaders=%08X/%08X slots=%X rt=%u/%ux%u",
            d->frame, vertex, pixel, color_hits, fb_color[0].tex,
            d->rt[0] ? d->rt[0]->width : 0, d->rt[0] ? d->rt[0]->height : 0);
    for (unsigned slot = 0; slot < 20 && audit_sample_records < 16; ++slot) if (srgb_slots & (1u << slot)) {
        d3d_texture *t = (d3d_texture *)d->st.textures[slot];
        if (t->fmt->depth || t->fmt->is_float) continue;
        ++audit_sample_records;
        void_log("[gles-audit] sample frame=%u shaders=%08X/%08X slot=%u tex=%u target=%X fmt=%u native=%X size=%ux%u levels=%u",
            d->frame, vertex, pixel, slot, t->gl, t->target, t->format,
            TEX_RT(t)->rt_native ? TEX_RT(t)->rt_native->internal : 0, t->width, t->height, t->levels);
    }
    if (d->ds) return;
    ++depth_trace_null;
    if (!fb_depth_point || fb_depth_point == FB_UNKNOWN || !fb_depth.tex || fb_depth.tex == FB_UNKNOWN) return;
    ++depth_trace_retained;
    uint32_t hits = retained_depth_sampler_mask(d, ps, vs);
    if (hits) ++depth_trace_aliases;
    if (hits ? depth_trace_hits >= 12 : depth_trace_samples >= 4) return;
    if (hits) ++depth_trace_hits; else ++depth_trace_samples;
    char textures[1024] = {0};
    size_t used = 0;
    for (unsigned slot = 0; slot < 20; ++slot) {
        if (slot < 16 ? !(ps & (1u << slot)) : !(vs & (1u << (slot - 16)))) continue;
        d3d_texture *t = (d3d_texture *)d->st.textures[slot];
        int n = snprintf(textures + used, sizeof textures - used,
            " %c%u=%u/%X(t=%u,levels=%u,lod=%u,mip=%u)", slot < 16 ? 'p' : 'v', slot < 16 ? slot : slot - 16,
            unit_tex[slot], unit_target[slot], t ? t->gl : 0, t ? t->levels : 0, t ? TEX_RT(t)->rt_lod : 0, d->st.ss[slot][7]);
        if (n < 0 || (size_t)n >= sizeof textures - used) break;
        used += (size_t)n;
    }
    void_log("[depth-trace] %s frame=%u draw=%llu rt=%u/%ux%u depth=%u point=%X level=%d layer=%d size=%ux%u ps=%X vs=%X hit=%X shaders=%08X/%08X%s",
        hits ? "alias" : "sample", d->frame, (unsigned long long)draw_calls, fb_color[0].tex,
        d->rt[0] ? d->rt[0]->width : 0, d->rt[0] ? d->rt[0]->height : 0, fb_depth.tex, fb_depth_point,
        fb_depth.level, fb_depth.layer, fb_depth_w, fb_depth_h, ps, vs, hits, vertex, pixel, textures);
}

static void depth_trace_present(d3d_device *d)
{
    if (depth_trace_remaining && !--depth_trace_remaining) {
        void_log("[depth-trace] end frame=%u draws=%llu nullDS=%llu retainedDS=%llu aliasDraws=%llu records=%u",
            d->frame, (unsigned long long)depth_trace_draws, (unsigned long long)depth_trace_null,
            (unsigned long long)depth_trace_retained, (unsigned long long)depth_trace_aliases,
            depth_trace_samples + depth_trace_hits);
        void_log("[gles-audit] end frame=%u draws=%llu srgbReadDraws=%llu srgbWriteDraws=%llu clipDraws=%llu colorAliasDraws=%llu records=%u",
            d->frame, (unsigned long long)depth_trace_draws, (unsigned long long)audit_srgb_reads,
            (unsigned long long)audit_srgb_writes, (unsigned long long)audit_clip_draws,
            (unsigned long long)audit_color_aliases, audit_records);
        void_log("[gles-audit] repairs depth=%llu color=%llu postDepthAliasDraws=%llu postColorAliasDraws=%llu",
            (unsigned long long)audit_depth_repairs, (unsigned long long)audit_color_repairs,
            (unsigned long long)audit_post_depth_aliases, (unsigned long long)audit_post_color_aliases);
    }
    if (!__atomic_exchange_n(&depth_trace_requested, 0u, __ATOMIC_RELAXED)) return;
    depth_trace_remaining = 120;
    depth_trace_samples = depth_trace_hits = 0;
    depth_trace_draws = depth_trace_null = depth_trace_retained = depth_trace_aliases = 0;
    audit_srgb_reads = audit_srgb_writes = audit_clip_draws = audit_color_aliases = 0;
    audit_records = 0;
    audit_write_records = audit_alias_records = audit_sample_records = 0;
    audit_depth_repairs = audit_color_repairs = audit_post_depth_aliases = audit_post_color_aliases = 0;
    void_log("[depth-trace] begin after frame=%u frames=120 maxRecords=16", d->frame);
}

/* The game's full-screen flare composite reads its previous color while
 * replacing selected pixels. GLES attachment feedback is
 * undefined even if the shader reads the same pixel. Snapshot each consumed
 * attachment once per draw, preserving stored channels and HDR precision. */
static int snapshot_color_feedback(d3d_device *d, const gl_targets *targets, uint32_t ps, uint32_t vs)
{
    int copied[4] = {0}, changed = 0;
    for (unsigned slot = 0; slot < 20; ++slot) {
        if (slot < 16 ? !(ps & (1u << slot)) : !(vs & (1u << (slot - 16)))) continue;
        d3d_texture *t = (d3d_texture *)d->st.textures[slot];
        if (!t || !t->gl) continue;
        for (unsigned rt = 0; rt < 4; ++rt) {
            d3d_surface *source = targets->color[rt];
            if (!source || source->container != t) continue;
            if (source->multisample || t->target != GL_TEXTURE_2D || t->levels != 1 || source->level || !source->fmt || source->fmt->depth) {
                static unsigned warned;
                if (warned++ < 4) void_log("[gl] unsupported color feedback shape rt=%u target=%X levels=%u samples=%u", rt, t->target, t->levels, source->multisample);
                continue;
            }
            d3d_surface *copy = color_feedback[rt];
            if (effect_disabled & EFFECT_COLOR) { copy = &effect_neutral[0]; copied[rt] = 1; }
            if (!copied[rt]) {
                int retried = 0;
                GLenum error = GL_NO_ERROR;
                if (!copy || copy->width != source->width || copy->height != source->height || copy->format != source->format) {
                    d3d_surface_free_gpu(copy);
                    color_feedback[rt] = NULL;
                    do { copy = effect_surface(d, source, &error); }
                    while (effect_retry(error, &retried, EFFECT_COLOR, "color feedback allocation"));
                    color_feedback[rt] = copy;
                }
                if (!copy) {
                    copy = &effect_neutral[0];
                    goto color_copy_done;
                }
                if (!read_fbo) { glGenFramebuffers(1, &read_fbo); glGenFramebuffers(1, &draw_fbo); }
                glBindFramebuffer(GL_READ_FRAMEBUFFER, read_fbo);
                attach_read(GL_COLOR_ATTACHMENT0, source);
                glBindFramebuffer(GL_DRAW_FRAMEBUFFER, draw_fbo);
                attach(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, copy);
                glDisable(GL_SCISSOR_TEST);
                if (srgb_write_control) glDisable(GL_FRAMEBUFFER_SRGB_EXT);
                glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
                do {
                    glBlitFramebuffer(0, 0, (GLint)source->width, (GLint)source->height,
                        0, 0, (GLint)copy->width, (GLint)copy->height, GL_COLOR_BUFFER_BIT, GL_NEAREST);
                    error = glGetError();
                } while (effect_retry(error, &retried, EFFECT_COLOR, "color feedback copy"));
                if (error) {
                    attach(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, NULL);
                    d3d_surface_free_gpu(color_feedback[rt]);
                    color_feedback[rt] = NULL;
                    copy = &effect_neutral[0];
                }
color_copy_done:
                copied[rt] = 1;
                static int logged;
                if (!logged && copy != &effect_neutral[0]) {
                    logged = 1;
                    void_log("[gl] color feedback snapshot %ux%u format=%u", copy->width, copy->height, copy->format);
                }
            }
            if (effect_disabled & EFFECT_COLOR) copy = &effect_neutral[0];
            if (copy == &effect_neutral[0] || !copy->gl) {
                glBindFramebuffer(GL_FRAMEBUFFER, fbo);
                d->fbo_dirty = 1;
                raster_state_valid = 0;
                return -1;
            }
            GLuint texture = copy->gl;
            int decode_in_shader = d->st.ss[slot][11] && slot < 16 && !gles_srgb_legacy() && srgb_read_format(t->format) &&
                srgb_pixel_decode(d, t, NULL, NULL);
            if (copy != &effect_neutral[0] && d->st.ss[slot][11] && copy->fmt->internal == GL_RGBA8 && !decode_in_shader &&
                (slot >= 16 || gles_srgb_legacy() || srgb_read_format(t->format))) {
                GLuint view = srgb_rgba_view(texture, GL_TEXTURE_2D, 1);
                if (view) texture = view;
            }
            activate_unit(slot);
            glBindTexture(GL_TEXTURE_2D, texture);
            unit_tex[slot] = texture;
            unit_storage[slot] = copy->gl;
            unit_target[slot] = GL_TEXTURE_2D;
            changed = 1;
            break;
        }
    }
    if (changed) {
        glBindFramebuffer(GL_FRAMEBUFFER, fbo);
        d->fbo_dirty = 1;
        bind_draw_targets(d, targets);
        raster_state_valid = 0;
        uint32_t viewport[4];
        ui_rect(d, d->st.viewport, viewport);
        apply_draw_state(d, targets->depth, viewport);
    }
    return changed;
}

static volatile int gles_light = -1;      /* option gles-light, d3d9_gllight.inc */
static void light_copy_depth(GLint w, GLint h);
static int light_covers;                  /* 1: the draw at hand replaces the whole colour of its target; 2: and light_depth has said so */
static void light_depth(const d3d_surface *z, GLuint copy, int covers);
static int light_wants_depth(void);
static int swap_read(d3d_device *d, const gl_targets *targets, uint32_t slots);

/* The second texture for a depth buffer that is read while it is attached. */
static d3d_surface *depth_feedback_for(d3d_device *d, const d3d_surface *source)
{
    if (effect_disabled & EFFECT_DEPTH) return NULL;
    d3d_surface *copy = depth_feedback;
    if (copy && copy->width == source->width && copy->height == source->height && copy->format == source->format) return copy;
    d3d_surface_free_gpu(copy);
    depth_feedback = NULL;
    int retried = 0;
    GLenum error;
    do { copy = effect_surface(d, source, &error); }
    while (effect_retry(error, &retried, EFFECT_DEPTH, "depth feedback allocation"));
    depth_feedback = copy;
    depth_feedback_valid = 0;
    return copy;
}

static int repair_depth_feedback(d3d_device *d, const gl_targets *targets, uint32_t ps, uint32_t vs)
{
    if (!fb_depth_point || fb_depth_point == FB_UNKNOWN || !fb_depth.tex || fb_depth.tex == FB_UNKNOWN) return 1;
    uint32_t slots = 0;
    for (unsigned slot = 0; slot < 20; ++slot) {
        if (slot < 16 ? !(ps & (1u << slot)) : !(vs & (1u << (slot - 16)))) continue;
        if (unit_storage[slot] == fb_depth.tex) slots |= 1u << slot;
    }
    if (!slots) return 1;
    if (depth_moved == fb_depth.tex && swap_read(d, targets, slots)) return 1;
    /* A draw without depth and stencil tests reads the copy as well while there is one: the pass goes on. */
    int copied = gles_light > 0 && depth_feedback && depth_feedback_valid && depth_feedback_source == fb_depth.tex;
    if (!copied && (!d->ds || (!d->st.rs[7] && !d->st.rs[52]))) {
        glFramebufferTexture2D(GL_FRAMEBUFFER, fb_depth_point, GL_TEXTURE_2D, 0, 0);
        fb_depth = (fb_attachment){0};
        fb_depth_point = 0;
        fb_depth_w = fb_depth_h = 0;
        d->fbo_dirty = 1;
        if (depth_trace_remaining) ++audit_depth_repairs;
        return 1;
    }
    d3d_surface *source = targets->depth;
    if (!copied && (!source || source->multisample || (source->container && (source->container->target != GL_TEXTURE_2D || source->container->levels != 1))))
        void_fatal("Unsupported GLES sampled depth feedback shape");
    d3d_surface *copy = copied ? depth_feedback : depth_feedback_for(d, source);
    GLuint storage = copied ? depth_feedback_source : attachment_of(source).tex;
    int fallback = !copy;
    if (fallback) copy = &effect_neutral[1];
    if (!fallback && (!depth_feedback_valid || depth_feedback_source != storage)) {
        depth_moved = 0;                      /* what the second texture held is gone */
        if (!read_fbo) { glGenFramebuffers(1, &read_fbo); glGenFramebuffers(1, &draw_fbo); }
        glBindFramebuffer(GL_READ_FRAMEBUFFER, read_fbo);
        attach_read(depth_attachment(source), source);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, draw_fbo);
        attach(GL_DRAW_FRAMEBUFFER, depth_attachment(copy), copy);
        glDisable(GL_SCISSOR_TEST);
        glDepthMask(GL_TRUE);
        /* The old content must not be invalidated here: then the copy of a Mali-G615 (r44p1) gets the depth of the frame
         * before instead of the G-buffer just drawn, and the lighting hands the wrong depth on from frame to frame. */
        int retried = 0;
        GLenum error;
        do {
            light_copy_depth((GLint)source->width, (GLint)source->height);
            error = glGetError();
        } while (effect_retry(error, &retried, EFFECT_DEPTH, "depth feedback copy"));
        fallback = error != GL_NO_ERROR;
        depth_feedback_source = fallback ? 0 : storage;
        depth_feedback_valid = !fallback;
        if (fallback) {
            attach(GL_DRAW_FRAMEBUFFER, depth_attachment(copy), NULL);
            d3d_surface_free_gpu(depth_feedback);
            depth_feedback = NULL;
            copy = &effect_neutral[1];
        }
        static int logged;
        if (!logged && !fallback) { logged = 1; void_log("[gl] depth feedback snapshot %ux%u format=%u", copy->width, copy->height, copy->format); }
        glBindFramebuffer(GL_FRAMEBUFFER, fbo);
        d->fbo_dirty = 1;
        bind_draw_targets(d, targets);
        if (!fallback && light_wants_depth()) { light_depth(source, copy->gl, light_covers); light_covers *= 2; }
        raster_state_valid = 0;
        uint32_t viewport[4];ui_rect(d, d->st.viewport, viewport);
        apply_draw_state(d, targets->depth, viewport);
    }
    if (fallback) {
        depth_feedback_valid = 0; depth_feedback_source = 0; depth_moved = 0;
        /* ALWAYS without stencil needs no attachment: preserve and read the real depth. */
        if (!d->st.rs[52] && (!d->st.rs[7] || d->st.rs[23] == 8)) {
            glFramebufferTexture2D(GL_FRAMEBUFFER, fb_depth_point, GL_TEXTURE_2D, 0, 0);
            fb_depth = (fb_attachment){0};
            fb_depth_point = 0;
            fb_depth_w = fb_depth_h = 0;
            d->fbo_dirty = 1;
            return 1;
        }
        /* A neutral sample must never be written over the game's depth. */
        if (d->st.rs[7] && d->st.rs[14]) return 0;
    }
    if (!copy->gl) return 0;
    for (unsigned slot = 0; slot < 20; ++slot) if (slots & (1u << slot)) {
        activate_unit(slot);
        glBindTexture(GL_TEXTURE_2D, copy->gl);
        unit_tex[slot] = unit_storage[slot] = copy->gl;
        unit_target[slot] = GL_TEXTURE_2D;
    }
    if (depth_trace_remaining) ++audit_depth_repairs;
    return 1;
}


/* ------------------------------------------------------------ attributes */
typedef struct { GLint size; GLenum type; GLboolean norm; } attr_format;
static const attr_format attr_formats[] = {
    {1, GL_FLOAT, GL_FALSE}, {2, GL_FLOAT, GL_FALSE}, {3, GL_FLOAT, GL_FALSE}, {4, GL_FLOAT, GL_FALSE},
    {4, GL_UNSIGNED_BYTE, GL_TRUE}, {4, GL_UNSIGNED_BYTE, GL_FALSE}, {2, GL_SHORT, GL_FALSE}, {4, GL_SHORT, GL_FALSE},
    {4, GL_UNSIGNED_BYTE, GL_TRUE}, {2, GL_SHORT, GL_TRUE}, {4, GL_SHORT, GL_TRUE}, {2, GL_UNSIGNED_SHORT, GL_TRUE},
    {4, GL_UNSIGNED_SHORT, GL_TRUE}, {4, GL_UNSIGNED_INT_2_10_10_10_REV, GL_FALSE}, {4, GL_INT_2_10_10_10_REV, GL_TRUE},
    {2, GL_HALF_FLOAT, GL_FALSE}, {4, GL_HALF_FLOAT, GL_FALSE},
};
static const uint8_t attr_bytes[] = {4, 8, 12, 16, 4, 4, 4, 8, 4, 4, 8, 4, 8, 4, 4, 4, 8};

static const d3d_vertex_element *find_element(d3d_device *d, int usage, int index)
{
    return d3d_decl_element((const d3d_decl *)d->st.decl, (unsigned)usage, (unsigned)index);
}

static int bgra_of(d3d_device *d, int usage, int index)
{
    const d3d_vertex_element *e = find_element(d, usage, index);
    return e && e->type == 4;
}

void d3d_buffer_flush(d3d_buffer *b);
void d3d_buffer_flush_range(d3d_buffer *b, uint32_t lo, uint32_t hi);

/* Bound the bytes the GPU actually fetches, not the pooled allocator's whole
 * Lock(0, 0). Reuse a scanned index range until its next writable lock. */
int d3d_draw_vertex_bounds(d3d_buffer *ib, const void *up_indices, int up_i32,
    uint32_t start, uint32_t count, int indexed, uint32_t base, uint32_t start_index,
    uint32_t *first, uint32_t *last)
{
    if (!count) return 0;
    if (!indexed) {
        uint64_t end = (uint64_t)start + count - 1u;
        if (end > UINT32_MAX) return 0;
        *first = start; *last = (uint32_t)end; return 1;
    }
    int i32 = up_indices ? up_i32 : ib && ib->format == 102;
    const uint8_t *indices = (const uint8_t *)up_indices;
    uint32_t lo = UINT32_MAX, hi = 0;
    int cached = 0;
    if (!indices) {
        uint64_t offset = (uint64_t)start_index * (i32 ? 4u : 2u);
        uint64_t end = offset + (uint64_t)count * (i32 ? 4u : 2u);
        if (!ib || end > ib->size) return 0;
        cached = !BUF_RT(ib)->rt_locks && ib->bounds_count == count && ib->bounds_start == start_index && ib->bounds_format == ib->format;
        if (cached) { lo = ib->bounds_lo; hi = ib->bounds_hi; }
        else {
            uint32_t shadow = BUF_RT(ib)->rt_shadow ? BUF_RT(ib)->rt_shadow : ib->shadow;
            if (!shadow) return 0;
            indices = (const uint8_t *)GPTR(shadow) + offset;
        }
    }
    if (!cached && i32) {
        for (uint32_t i = 0; i < count; ++i) {
            uint32_t v; memcpy(&v, indices + (size_t)i * 4u, 4);
            if (v < lo) lo = v;
            if (v > hi) hi = v;
        }
    } else if (!cached) {
        for (uint32_t i = 0; i < count; ++i) {
            uint16_t v; memcpy(&v, indices + (size_t)i * 2u, 2);
            if (v < lo) lo = v;
            if (v > hi) hi = v;
        }
    }
    if (!up_indices && !BUF_RT(ib)->rt_locks && !cached) {
        ib->bounds_start = start_index; ib->bounds_count = count; ib->bounds_format = ib->format;
        ib->bounds_lo = lo; ib->bounds_hi = hi;
    }
    int64_t low = (int64_t)lo + (int32_t)base, high = (int64_t)hi + (int32_t)base;
    if (low < 0 || high > UINT32_MAX) return 0;
    *first = (uint32_t)low; *last = (uint32_t)high; return 1;
}

static void buffer_flush_vertices(d3d_buffer *b, uint64_t offset, uint32_t stride,
    uint32_t bytes, uint32_t first, uint32_t last, int bounded)
{
    if (!bounded || offset >= b->size) { d3d_buffer_flush(b); return; }
    /* GL interprets zero stride as tightly packed attributes. */
    if (!stride) stride = bytes;
    uint64_t lo = offset + (uint64_t)first * stride;
    uint64_t hi = offset + (uint64_t)last * stride + bytes;
    if (hi > b->size || lo >= hi) d3d_buffer_flush(b);
    else d3d_buffer_flush_range(b, (uint32_t)lo, (uint32_t)hi);
}

static int draw_stream_range(uint32_t buffer_size, uint32_t stream_offset, uint32_t stride,
    uint32_t attr_end, uint32_t first, uint32_t last, uint32_t *out_lo, uint32_t *out_bytes)
{
    if (!stride || !attr_end || first > last) return 0;
    uint64_t lo = (uint64_t)stream_offset + (uint64_t)first * stride;
    uint64_t hi = (uint64_t)stream_offset + (uint64_t)last * stride + attr_end;
    if (hi > buffer_size || lo >= hi) return 0;
    *out_lo = (uint32_t)lo; *out_bytes = (uint32_t)(hi - lo); return 1;
}

static int draw_rebase(uint32_t base, uint32_t first, int indexed, int32_t *out_base)
{
    int64_t value = indexed ? (int64_t)(int32_t)base - first : 0;
    if (value < INT32_MIN || value > INT32_MAX) return 0;
    *out_base = (int32_t)value; return 1;
}
int d3d_shader_bind2(d3d_device *dev, d3d_shader *vs, d3d_shader *ps, int (*bgra)(d3d_device *, int, int),
    int *attr_count, const int **attr_usage, const int **attr_index, uint32_t *ps_samplers, uint32_t *vs_samplers,
    const int **ps_types, const int **vs_types);
void d3d_shader_upload(d3d_device *dev, float half_x, float half_y, int alpha_func, float alpha_ref);

static GLuint up_vbo, up_ibo;
static GLuint stream_vbos[16];

/* Per-draw uploads go to one persistently mapped buffer (GL_EXT_buffer_storage):
 * RING_SEGMENTS segments, one per frame in flight, each reused only after the
 * fence of the frame that last wrote it. A fresh glBufferData store per draw
 * cost an allocation and the driver's own copy ~430 times a frame. A frame
 * that outgrows its segment uploads the rest the old way. */
extern void d3d_gpumem_stream(unsigned name, uint64_t bytes, int orphan);
#define RING_SEGMENTS 3u
static uint32_t ring_segment_bytes=16u<<20;
#define RING_SEGMENT_BYTES ring_segment_bytes
static GLuint ring_buffer;
static uint8_t *ring_map;
static uint32_t ring_segment, ring_used;
static GLsync ring_fence[RING_SEGMENTS];
static int ring_state;                   /* 0 untried, 1 mapped, -1 unavailable */
static uint32_t stream_ring[16];         /* this draw's ring offset per stream, or UINT32_MAX */
static uint32_t sparse_ring_at;          /* ring offset of this draw's sparse gather, or UINT32_MAX */

static int ring_ready(void)
{
    if (ring_state) return ring_state > 0;
    ring_state = -1;
    const char *extensions = (const char *)glGetString(GL_EXTENSIONS);
    if (!extensions || !strstr(extensions, "GL_EXT_buffer_storage") || getenv("VOID_NO_RING")) return 0;
    PFNGLBUFFERSTORAGEEXTPROC storage = (PFNGLBUFFERSTORAGEEXTPROC)eglGetProcAddress("glBufferStorageEXT");
    if (!storage) return 0;
    GLbitfield flags = GL_MAP_WRITE_BIT | GL_MAP_PERSISTENT_BIT_EXT | GL_MAP_COHERENT_BIT_EXT;
    long ram_pages=sysconf(_SC_PHYS_PAGES), ram_page=sysconf(_SC_PAGESIZE);
    if(ram_pages>0 && ram_page>0 && (uint64_t)ram_pages*ram_page<(UINT64_C(4)<<30))ring_segment_bytes=4u<<20;
    GLsizeiptr bytes = (GLsizeiptr)RING_SEGMENTS * RING_SEGMENT_BYTES;
    glGenBuffers(1, &ring_buffer);
    glBindBuffer(GL_COPY_WRITE_BUFFER, ring_buffer);
    storage(GL_COPY_WRITE_BUFFER, bytes, NULL, flags);
    ring_map = (uint8_t *)glMapBufferRange(GL_COPY_WRITE_BUFFER, 0, bytes, flags);
    if (!ring_map) {
        void_log("[gl] streaming ring unavailable (%04X)", glGetError());
        glDeleteBuffers(1, &ring_buffer);
        ring_buffer = 0;
        return 0;
    }
    d3d_gpumem_stream(ring_buffer,bytes,0);
    ring_segment = ring_used = 0;
    ring_state = 1;
    void_log("[gl] streaming ring: %u x %u MiB", RING_SEGMENTS, RING_SEGMENT_BYTES >> 20);
    return 1;
}

/* Room for `bytes` in this frame's segment, 16-byte aligned, or NULL. */
static uint8_t *ring_alloc(uint32_t bytes, uint32_t *offset)
{
    if (!bytes || !ring_ready()) return NULL;
    uint32_t at = (ring_used + 15u) & ~15u;
    if ((uint64_t)at + bytes > RING_SEGMENT_BYTES) return NULL;
    ring_used = at + bytes;
    *offset = ring_segment * RING_SEGMENT_BYTES + at;
    return ring_map + *offset;
}

/* Frames sent to the GPU, and how many of them it has finished for certain (d3d9_glarena.inc). */
uint32_t d3d_gl_frames_sent, d3d_gl_frames_done;
int d3d_gl_ring_active(void) { return gles_minor >= 1 && base_vertex_native && ring_ready(); }

/* After a frame's last draw: fence its segment, move to the next one and wait
 * for the GPU to finish the frame that used it RING_SEGMENTS frames ago. */
static void ring_frame_end(void)
{
    if (ring_state <= 0) return;
    if (ring_fence[ring_segment]) glDeleteSync(ring_fence[ring_segment]);
    ring_fence[ring_segment] = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
    if (ring_fence[ring_segment]) ++d3d_gl_frames_sent;
    ring_segment = (ring_segment + 1u) % RING_SEGMENTS;
    ring_used = 0;
    GLsync fence = ring_fence[ring_segment];
    if (!fence) return;
    int finished = 0;
    for (int waits = 0;; ++waits) {
        GLenum result = glClientWaitSync(fence, GL_SYNC_FLUSH_COMMANDS_BIT, 1000000000ull);
        if (result == GL_ALREADY_SIGNALED || result == GL_CONDITION_SATISFIED) { finished = 1; break; }
        if (result == GL_WAIT_FAILED) { void_log("[gl] streaming ring fence wait failed %04X", glGetError()); break; }
        if (waits < 3 || waits % 10 == 9) void_log("[gl] streaming ring: GPU still on segment %u after %d s", ring_segment, waits + 1);
    }
    glDeleteSync(fence);
    ring_fence[ring_segment] = 0;
    /* The segment that comes next was used RING_SEGMENTS - 1 frames before the one just sent. */
    if (finished) d3d_gl_frames_done = d3d_gl_frames_sent - (RING_SEGMENTS - 1u);
}

static void ring_release(void)
{
    for (unsigned i = 0; i < RING_SEGMENTS; ++i)
        if (ring_fence[i]) { glDeleteSync(ring_fence[i]); ring_fence[i] = 0; }
    if (ring_buffer) {
        d3d_gpumem_stream(ring_buffer,0,0);
        glBindBuffer(GL_COPY_WRITE_BUFFER, ring_buffer);
        glUnmapBuffer(GL_COPY_WRITE_BUFFER);
        glDeleteBuffers(1, &ring_buffer);
    }
    ring_buffer = 0;
    ring_map = NULL;
    ring_state = 0;
    ring_segment = ring_used = 0;
}

static void effect_trim(void)
{
    /* No pending GPU references; CPU data for the current draw must stay alive. */
    glFinish();
    extern void d3d_gl_trim_arenas(void);
    d3d_gl_trim_arenas();
    for (unsigned i = 0; i < FB_KEEP; ++i) if (fb_keep[i].name && fb_keep[i].name != fbo) {
        glDeleteFramebuffers(1, &fb_keep[i].name);
        memset(&fb_keep[i], 0, sizeof fb_keep[i]);
    }
    for (unsigned i = 0; i < FB_RING; ++i) if (fb_ring[i].name && fb_ring[i].name != fbo) {
        glDeleteFramebuffers(1, &fb_ring[i].name);
        memset(&fb_ring[i], 0, sizeof fb_ring[i]);
    }
}

/* One draw's stream data: into the ring when it has room, else a fresh store. */
static void draw_stream_upload(unsigned stream, uint32_t size, const void *data)
{
    uint32_t at;
    uint8_t *dst = ring_alloc(size, &at);
    if (dst) {
        memcpy(dst, data, size);
        stream_ring[stream] = at;
    } else {
        stream_ring[stream] = UINT32_MAX;
        if (!stream_vbos[stream]) glGenBuffers(1, &stream_vbos[stream]);
        glBindBuffer(GL_COPY_WRITE_BUFFER, stream_vbos[stream]);
        d3d_gpumem_stream(stream_vbos[stream],size,1);
        glBufferData(GL_COPY_WRITE_BUFFER, size, data, GL_STREAM_DRAW);
    }
}
static uint32_t enabled_attribs;

/* Sparse pooled meshes need only their referenced vertices. Scratch is bounded
 * independently of the source envelope; every unsupported case keeps the old path. */
#define SPARSE_MAX_INDICES 262144u
#define SPARSE_MAX_BYTES (8u * 1024u * 1024u)
typedef struct { uint32_t raw, dense_plus_one; } sparse_index_entry;
static uint32_t *sparse_indices, *sparse_vertices;
static sparse_index_entry *sparse_hash;
static uint8_t *sparse_data;
static uint32_t sparse_capacity, sparse_hash_capacity, sparse_data_capacity;
/* Spans up to this many vertices use a direct map instead of the hash. */
#define SPARSE_MAX_SPAN (1u << 20)
#define SPARSE_DENSE_BITS 18u
#define SPARSE_DENSE_MASK ((1u << SPARSE_DENSE_BITS) - 1u)
#define SPARSE_GENERATION_MAX (UINT32_MAX >> SPARSE_DENSE_BITS)
_Static_assert(SPARSE_MAX_INDICES <= SPARSE_DENSE_MASK + 1u, "sparse dense index must fit its packed entry");
typedef uint32_t sparse_map_entry;
static sparse_map_entry *sparse_map;
static uint32_t sparse_map_capacity, sparse_map_generation;

/* One entry per vertex of the draw's referenced span, valid when stamped with
 * this draw's generation: nothing is cleared per draw, and neighbouring
 * indices stay neighbours in memory (hashing scattered every lookup into a
 * cache miss). Packing the dense index and stamp halves this hot map's cache
 * footprint. Dense numbers follow first use, exactly as with the hash. */
static int draw_sparse_map(const uint8_t *source, uint32_t unit, uint32_t count, uint32_t base,
    uint32_t first, uint32_t last, uint32_t *unique_count)
{
    uint32_t span = last - first + 1u;
    if (sparse_map_capacity < span) {
        uint32_t capacity = 4096;
        while (capacity < span) capacity *= 2;
        sparse_map_entry *map = calloc(capacity, sizeof *map);
        if (!map) return 0;
        free(sparse_map);
        sparse_map = map; sparse_map_capacity = capacity; sparse_map_generation = 0;
    }
    if (++sparse_map_generation > SPARSE_GENERATION_MAX) {
        memset(sparse_map, 0, (size_t)sparse_map_capacity * sizeof *sparse_map);
        sparse_map_generation = 1;
    }
    uint32_t generation = sparse_map_generation << SPARSE_DENSE_BITS, unique = 0;
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t raw;
        if (unit == 4) memcpy(&raw, source + (size_t)i * 4u, 4);
        else { uint16_t value; memcpy(&value, source + (size_t)i * 2u, 2); raw = value; }
        int64_t vertex = (int64_t)raw + (int32_t)base;
        if (vertex < first || vertex > last) return 0;
        sparse_map_entry *e = &sparse_map[(uint32_t)vertex - first];
        /* Subtraction extracts the dense index only when this draw's stamp matches. */
        uint32_t dense = *e - generation;
        if (dense > SPARSE_DENSE_MASK) {
            dense = unique;
            *e = generation | unique;
            sparse_vertices[unique++] = (uint32_t)vertex;
        }
        sparse_indices[i] = dense;
    }
    *unique_count = unique;
    return 1;
}

static int draw_sparse_indices(d3d_buffer *ib, uint32_t start_index, uint32_t count,
    uint32_t base, uint32_t first, uint32_t last, uint32_t *unique_count)
{
    if (!ib || !count || count > SPARSE_MAX_INDICES || first > last) return 0;
    uint32_t unit = ib->format == 102 ? 4u : 2u;
    uint64_t begin = (uint64_t)start_index * unit, end = begin + (uint64_t)count * unit;
    if (end > ib->size) return 0;
    uint32_t capacity = 256;
    while (capacity < count) capacity *= 2;
    if (sparse_capacity < capacity) {
        uint32_t *work = realloc(sparse_indices, (size_t)capacity * 2u * sizeof *work);
        if (!work) return 0;
        sparse_indices = work; sparse_capacity = capacity; sparse_vertices = work + capacity;
    }
    if ((uint64_t)last - first < SPARSE_MAX_SPAN)
        return draw_sparse_map((const uint8_t *)GPTR(BUF_RT(ib)->rt_shadow) + begin, unit, count, base, first, last, unique_count);
    uint32_t slots = capacity * 2u;
    if (sparse_hash_capacity < slots) {
        sparse_index_entry *hash = realloc(sparse_hash, (size_t)slots * sizeof *hash);
        if (!hash) return 0;
        sparse_hash = hash; sparse_hash_capacity = slots;
    }
    memset(sparse_hash, 0, (size_t)slots * sizeof *sparse_hash);
    const uint8_t *source = (const uint8_t *)GPTR(BUF_RT(ib)->rt_shadow) + begin;
    uint32_t unique = 0;
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t raw;
        if (unit == 4) memcpy(&raw, source + (size_t)i * 4u, 4);
        else { uint16_t value; memcpy(&value, source + (size_t)i * 2u, 2); raw = value; }
        int64_t vertex = (int64_t)raw + (int32_t)base;
        if (vertex < first || vertex > last) return 0;
        uint32_t hash = raw ^ (raw >> 16);
        hash *= 0x7FEB352Du; hash ^= hash >> 15; hash *= 0x846CA68Bu; hash ^= hash >> 16;
        uint32_t at = hash & (slots - 1u), probes = 0;
        while (sparse_hash[at].dense_plus_one && sparse_hash[at].raw != raw) {
            if (++probes > 64) return 0;
            at = (at + 1u) & (slots - 1u);
        }
        if (!sparse_hash[at].dense_plus_one) {
            sparse_hash[at] = (sparse_index_entry){raw, unique + 1u};
            sparse_vertices[unique++] = (uint32_t)vertex;
        }
        sparse_indices[i] = sparse_hash[at].dense_plus_one - 1u;
    }
    *unique_count = unique;
    return 1;
}

static int draw_sparse_gather(d3d_buffer *b, uint32_t offset, uint32_t stride, uint32_t attr_end,
    uint32_t unique, uint8_t *out, uint32_t out_bytes)
{
    if (!b || !out || !unique || !sparse_vertices || unique > sparse_capacity || !stride || !attr_end || attr_end > stride ||
        (uint64_t)(unique - 1u) * stride + attr_end != out_bytes) return 0;
    const uint8_t *shadow = (const uint8_t *)GPTR(BUF_RT(b)->rt_shadow);
    /* Fixed-size pieces inline; a memcpy call per small vertex dominated. */
    uint32_t wide = attr_end & ~15u, words = attr_end & 12u, tail = attr_end & 3u;
    for (uint32_t i = 0; i < unique; ++i) {
        uint64_t source = (uint64_t)offset + (uint64_t)sparse_vertices[i] * stride;
        if (source + attr_end > b->size) return 0;
        const uint8_t *from = shadow + source;
        uint8_t *to = out + (size_t)i * stride;
        uint32_t k = 0;
        for (; k < wide; k += 16) memcpy(to + k, from + k, 16);
        for (uint32_t w = 0; w < words; w += 4, k += 4) memcpy(to + k, from + k, 4);
        for (uint32_t t = 0; t < tail; ++t, ++k) to[k] = from[k];
    }
    return 1;
}

static uint32_t draw_sparse_prepare(d3d_device *d, uint32_t start_index, uint32_t count, uint32_t base,
    uint32_t first, uint32_t last, uint32_t instances, const uint32_t ends[16], const uint32_t ranges[16],
    uint32_t bytes[16], uint32_t offsets[16])
{
    if (!count || count > SPARSE_MAX_INDICES || (uint64_t)last - first + 1u <= (uint64_t)count * 2u) return 0;
    uint64_t old_bytes = 0, estimate = (uint64_t)count * 4u;
    for (unsigned stream = 0; stream < 16; ++stream) if (ends[stream]) {
        if (instances && (d->st.stream_freq[stream] & 0x80000000u)) continue;
        d3d_buffer *b = (d3d_buffer *)d->st.streams[stream];
        uint32_t stride = d->st.stream_stride[stream];
        if (!b || !stride || stride > INT32_MAX || ends[stream] > stride) return 0;
        estimate += (uint64_t)(count - 1u) * stride + ends[stream];
        if (d3d_buffer_local(b)) old_bytes += ranges[stream];
    }
    if (old_bytes <= estimate * 2u || estimate > SPARSE_MAX_BYTES) return 0;
    uint32_t unique;
    if (!draw_sparse_indices((d3d_buffer *)d->st.indices, start_index, count, base, first, last, &unique)) return 0;
    uint64_t total = 0;
    for (unsigned stream = 0; stream < 16; ++stream) if (ends[stream]) {
        if (instances && (d->st.stream_freq[stream] & 0x80000000u)) continue;
        uint64_t length = (uint64_t)(unique - 1u) * d->st.stream_stride[stream] + ends[stream];
        total = (total + 15u) & ~(uint64_t)15u;      /* each stream's attributes stay aligned in the ring */
        if (total + length > SPARSE_MAX_BYTES) return 0;
        offsets[stream] = (uint32_t)total; bytes[stream] = (uint32_t)length; total += length;
    }
    if (!total) return 0;
    /* Gather straight into this frame's ring segment when it has room; a
     * failed gather only leaves unused ring bytes behind. */
    uint32_t ring_at;
    uint8_t *dest = ring_alloc((uint32_t)total, &ring_at);
    sparse_ring_at = dest ? ring_at : UINT32_MAX;
    if (!dest) {
        if (sparse_data_capacity < total) {
            uint32_t capacity = 256;
            while (capacity < total) capacity *= 2;
            uint8_t *data = realloc(sparse_data, capacity);
            if (!data) return 0;
            sparse_data = data; sparse_data_capacity = capacity;
        }
        dest = sparse_data;
    }
    /* Finish every gather before GL changes, so allocation/range failure is a clean fallback. */
    for (unsigned stream = 0; stream < 16; ++stream) if (bytes[stream])
        if (!draw_sparse_gather((d3d_buffer *)d->st.streams[stream], d->st.stream_offset[stream],
                d->st.stream_stride[stream], ends[stream], unique, dest + offsets[stream], bytes[stream])) return 0;
    ++vb_sparse_calls; vb_sparse_saved += old_bytes - total;
    return unique;
}

/* A compact immutable data store per draw avoids both full pooled-buffer
 * copies and writes into storage still consumed by queued draws. Each stream
 * has its own object, so orphaning one cannot erase another in the same draw. */
static void draw_buffer_upload(GLuint *buffer, uint32_t size, const void *data)
{
    if (!*buffer) glGenBuffers(1, buffer);
    glBindBuffer(GL_COPY_WRITE_BUFFER, *buffer);
    d3d_gpumem_stream(*buffer,size,1);
    glBufferData(GL_COPY_WRITE_BUFFER, size, data, GL_STREAM_DRAW);
}

/* gl-lean, OpenGL ES 3.1: the vertex array object of a draw's attribute formats, streams and divisors, or NULL when the
 * draw needs the attribute pointers (3.0, folded base vertex, a stride of 0 = tightly packed, sizes over the limits). */
static vertex_layout *vertex_layout_for(const d3d_device *d, const d3d_vertex_element *const *elements, int count,
    uint32_t instances, int up, uint32_t up_stride)
{
    if (!gl_lean || gles_minor < 1 || !base_vertex_native) return NULL;
    uint32_t key[17], divisors = 0;
    for (int i = 0; i < count; ++i) {
        const d3d_vertex_element *e = elements[i];
        key[1 + i] = 0;
        if (!e) continue;
        unsigned s = e->stream;
        if (s >= 16 || e->offset > 2047) return NULL;
        int from_up = up && !s;
        if (!from_up && !d->st.streams[s]) continue;
        uint32_t stride = from_up ? up_stride : d->st.stream_stride[s];
        if (!stride || stride > 2048) return NULL;
        if (instances && (d->st.stream_freq[s] & 0x80000000u)) divisors |= 1u << s;
        key[1 + i] = 0x80000000u | (uint32_t)e->type << 20 | s << 16 | e->offset;
    }
    key[0] = (uint32_t)count | divisors << 16;
    size_t bytes = 4u * (size_t)(count + 1);
    if (lean_layout_last && !memcmp(lean_layout_last->key, key, bytes)) return lean_layout_last;
    uint32_t hash = 2166136261u;
    for (int i = 0; i <= count; ++i) hash = (hash ^ key[i]) * 16777619u;
    hash ^= hash >> 15;
    uint32_t at = hash & (2u * LEAN_LAYOUTS - 1u);
    for (; lean_layout_index[at]; at = (at + 1u) & (2u * LEAN_LAYOUTS - 1u)) {
        vertex_layout *l = &lean_layouts[lean_layout_index[at] - 1];
        if (!memcmp(l->key, key, bytes)) return lean_layout_last = l;
    }
    if (!lean_layouts && !(lean_layouts = calloc(LEAN_LAYOUTS, sizeof *lean_layouts))) return NULL;
    if (lean_layout_count == LEAN_LAYOUTS) {
        static int logged;
        if (!logged++) void_log("[gl] more than %u vertex layouts: starting over", LEAN_LAYOUTS);
        lean_drop_layouts();
        at = hash & (2u * LEAN_LAYOUTS - 1u);
    }
    vertex_layout *l = &lean_layouts[lean_layout_count++];
    lean_layout_index[at] = (uint16_t)lean_layout_count;
    memset(l, 0, sizeof *l);
    memcpy(l->key, key, bytes);
    glGenVertexArrays(1, &l->vao);
    glBindVertexArray(l->vao);
    for (int i = 0; i < count; ++i) if (key[1 + i]) {
        const attr_format *f = &attr_formats[elements[i]->type];
        glVertexAttribFormat((GLuint)i, f->size, f->type, f->norm, elements[i]->offset);
        glVertexAttribBinding((GLuint)i, elements[i]->stream);
        glEnableVertexAttribArray((GLuint)i);
        l->enabled |= 1u << i;
    }
    for (GLuint s = 0; s < 16; ++s) {
        l->stream[s].buffer = LEAN_UNKNOWN;
        if (divisors & (1u << s)) glVertexBindingDivisor(s, 1);
    }
    l->element = LEAN_UNKNOWN;
    return lean_layout_last = l;
}

static GLenum gl_mode(uint32_t p)
{
    switch (p) {
    case 1: return GL_POINTS;
    case 2: return GL_LINES;
    case 3: return GL_LINE_STRIP;
    case 5: return GL_TRIANGLE_STRIP;
    case 6: return GL_TRIANGLE_FAN;
    default: return GL_TRIANGLES;
    }
}

static uint64_t swap_ns;      /* time in eglSwapBuffers: vsync and the GPU catching up */

/* Last full-frame colour StretchRect destination. The gamma pass samples it.
 * The pointer is written and read on the render thread. */
static d3d_texture *gamma_scene;
static GLuint gamma_lut_tex, gamma_lut_samp;
static int gamma_fallback_logged;

extern int cdr_gamma_shader_unbound(const struct cdr_lib_shader *shader, int slot, int bound);
extern int cdr_gamma_frame_blit(int src_depth, int dst_depth, int has_container,
    unsigned sw, unsigned sh, unsigned dw, unsigned dh,
    unsigned sx0, unsigned sy0, unsigned sx1, unsigned sy1,
    unsigned dx0, unsigned dy0, unsigned dx1, unsigned dy1);
extern void cdr_gamma_identity_lut(uint8_t *rgba, unsigned width, unsigned height);

d3d_texture *d3d_gamma_frame(void) { return gamma_scene; }

void d3d_gamma_drop(d3d_texture *t)
{
    if (t && gamma_scene == t) gamma_scene = NULL;
}

static int gamma_texture_bound(d3d_device *d, d3d_texture *t)
{
    for (int i = 0; i < 4; ++i) {
        d3d_surface *s = d->rt[i];
        if (s && s->container == t) return 1;
    }
    return 0;
}

static void note_gamma_frame(d3d_surface *src, const uint32_t *sr, d3d_surface *dst, const uint32_t *dr)
{
    int src_depth = src && src->fmt && src->fmt->depth;
    int dst_depth = dst && dst->fmt && dst->fmt->depth;
    if (!cdr_gamma_frame_blit(src_depth, dst_depth, dst && dst->container != NULL,
            src ? src->width : 0, src ? src->height : 0, dst ? dst->width : 0, dst ? dst->height : 0,
            sr ? sr[0] : 0, sr ? sr[1] : 0, sr ? sr[2] : 0, sr ? sr[3] : 0,
            dr ? dr[0] : 0, dr ? dr[1] : 0, dr ? dr[2] : 0, dr ? dr[3] : 0))
        return;
    gamma_scene = dst->container;
}

/* The LUT is a raw GL texture. A stack d3d_texture would not satisfy TEX_RT. */
static void gamma_lut_bind(GLuint unit)
{
    if (!gamma_lut_tex) {
        glGenTextures(1, &gamma_lut_tex);
        activate_unit(unit);
        glBindTexture(GL_TEXTURE_2D, gamma_lut_tex);
        static uint8_t rgba[256 * 16 * 4];
        cdr_gamma_identity_lut(rgba, 256, 16);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 256, 16, 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
        glGenSamplers(1, &gamma_lut_samp);
        glSamplerParameteri(gamma_lut_samp, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glSamplerParameteri(gamma_lut_samp, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glSamplerParameteri(gamma_lut_samp, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glSamplerParameteri(gamma_lut_samp, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glSamplerParameteri(gamma_lut_samp, GL_TEXTURE_WRAP_R, GL_CLAMP_TO_EDGE);
    }
    if (unit_tex[unit] != gamma_lut_tex || unit_target[unit] != GL_TEXTURE_2D) {
        activate_unit(unit);
        glBindTexture(GL_TEXTURE_2D, gamma_lut_tex);
        unit_tex[unit] = gamma_lut_tex;
        unit_target[unit] = GL_TEXTURE_2D;
    }
    unit_storage[unit] = gamma_lut_tex;
    if (unit_sampler[unit] != gamma_lut_samp) {
        glBindSampler(unit, gamma_lut_samp);
        unit_sampler[unit] = gamma_lut_samp;
    }
}

static uint32_t up_draw_vertex_bytes(uint32_t vertex_count, int indexed, const void *up_indices, int up_index32,
    uint32_t up_stride)
{
    uint32_t vertices = vertex_count;
    if (indexed && up_indices) {
        uint32_t max = 0;
        for (uint32_t i = 0; i < vertex_count; ++i) {
            uint32_t v = up_index32 ? ((const uint32_t *)up_indices)[i] : ((const uint16_t *)up_indices)[i];
            if (v > max) max = v;
        }
        vertices = max + 1;
    }
    return vertices * up_stride;
}

static uint32_t pass_mask_held;   /* D3D state replaced for the current draw */
#include "d3d9_glchain.inc"
#include "d3d9_glpost.inc"
#include "d3d9_gllight.inc"
#include "d3d9_glswap.inc"
#include "d3d9_glshadow.inc"
#include "d3d9_gllamps.inc"

static int light_wants_depth(void) { return light_shifted && light_move && light_early; }

/* Option gles-fade (d3d9_glfade.inc): the key bit of a draw whose screen-door fade can not cut a pixel. */
#define FADE_DEFAULT 1
static int gles_fade = -1;
static uint32_t fade_key(const d3d_device *d)
{
    extern int d3d_gl_fade_shaders(d3d_shader *vs, d3d_shader *ps);
    d3d_shader *vs = (d3d_shader *)d->st.vs, *ps = (d3d_shader *)d->st.ps;
    if (gles_fade < 0) {
        const char *text = getenv("SS_GLES_FADE");
        gles_fade = text && *text ? atoi(text) != 0 : gpu_quality_default(d, FADE_DEFAULT, 2);
        void_log("[fade] option %d", gles_fade);
    }
    if (gles_fade <= 0 || !vs || !ps || !(d->st.vs_f[45][0] >= 0)) return 0;
    return d3d_gl_fade_shaders(vs->same ? vs->same : vs, ps->same ? ps->same : ps) ? 1u << 29 : 0;
}

static int fade_variant_failed(void)
{
    extern int d3d_shader_failure_exhausted(void);
    if (!d3d_shader_failure_exhausted() || !fade_key(RDEV)) return 0;
    void_log("[fade] failed variant: use the game's shader");
    gles_fade = 0;
    return 1;
}

static int gl_draw(d3d_device *d, uint32_t primitive, uint32_t start_vertex, uint32_t vertex_count,
    uint32_t prim_count, int indexed, uint32_t base_vertex, uint32_t start_index, uint32_t min_index,
    const void *up_vertices, uint32_t up_stride, uint32_t up_vertex_bytes, const void *up_indices, int up_index32)
{
    if (effect_attempted) effect_race(race_epoch(d));
    if (cdr_renderer_is_vulkan()) {
        int drawn = cdr_vk_draw(d, primitive, start_vertex, vertex_count, prim_count, indexed, base_vertex,
            start_index, min_index, up_vertices, up_stride, up_indices, up_index32);
        if (drawn) note_post_promotion_draw(d);
        return drawn;
    }
    (void)prim_count; (void)min_index; (void)up_vertex_bytes;
    d3d_gl_settle_errors();
    ++draw_calls;
    if (post_bits && d->st.ps && pass_kind((d3d_shader *)d->st.ps) & PASS_BLUR16) post_before_draw(d);      /* the chain returns early */
    int chained = chain_take(d, primitive, vertex_count, indexed, base_vertex, start_index, up_vertices, up_indices);
    if (chained == 1) return 1;
    if (!chained && d3d_gl_chain_held) d3d_gl_chain_make();
    if (post_take(d, primitive, start_vertex, vertex_count, indexed, base_vertex, start_index, up_vertices, up_indices)) return 1;
    drawid_draw(d, primitive, prim_count, vertex_count, indexed);
    d3d_shader *vs = (d3d_shader *)d->st.vs, *ps = (d3d_shader *)d->st.ps;
    /* Opt-in comparison of the tone-map input against Vulkan's frame trace. */
    static int tone_probe_enabled = -1;
    static unsigned tone_probe_draws;
    if (tone_probe_enabled < 0) {
        char path[1024];
        snprintf(path, sizeof path, "%s/gles-tonemap-trace", void_data_dir());
        tone_probe_enabled = access(path, F_OK) == 0;
    }
    if (tone_probe_enabled && ps && ps->lib && ps->lib->bytecode_key == UINT64_C(0xbbd2f62f47c9b06e)) {
        if (++tone_probe_draws % 30 == 0) {
            d3d_texture *t = (d3d_texture *)d->st.textures[11];
            GLfloat value[4] = {0};
            GLenum status = 0, err = 0;
            if (t && t->gl && t->target == GL_TEXTURE_2D) {
                GLint old_read = 0; GLuint fb = 0;
                glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &old_read);
                glGenFramebuffers(1, &fb);
                glBindFramebuffer(GL_READ_FRAMEBUFFER, fb);
                glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, t->gl, 0);
                status = glCheckFramebufferStatus(GL_READ_FRAMEBUFFER);
                if (status == GL_FRAMEBUFFER_COMPLETE)
                    glReadPixels((GLint)t->width / 2, (GLint)t->height / 2, 1, 1, GL_RGBA, GL_FLOAT, value);
                err = glGetError();
                glBindFramebuffer(GL_READ_FRAMEBUFFER, (GLuint)old_read);
                glDeleteFramebuffers(1, &fb);
            }
            void_log("[gles-tone] frame=%u input_fmt=%u exposure_fmt=%u target_fmt=%u s10_srgb=%u s10_filter=%u,%u,%u s11_srgb=%u s11_filter=%u,%u,%u status=%x err=%x value=%g,%g,%g,%g c100=%g,%g,%g,%g c101=%g,%g,%g,%g c102=%g,%g,%g,%g", d->frame, d->st.textures[10] ? ((d3d_texture *)d->st.textures[10])->format : 0, t ? t->format : 0, d->rt[0] ? ((d3d_surface *)d->rt[0])->format : 0, d->st.ss[10][11], d->st.ss[10][5], d->st.ss[10][6], d->st.ss[10][7], d->st.ss[11][11], d->st.ss[11][5], d->st.ss[11][6], d->st.ss[11][7], status, err, value[0], value[1], value[2], value[3], d->st.ps_f[100][0], d->st.ps_f[100][1], d->st.ps_f[100][2], d->st.ps_f[100][3], d->st.ps_f[101][0], d->st.ps_f[101][1], d->st.ps_f[101][2], d->st.ps_f[101][3], d->st.ps_f[102][0], d->st.ps_f[102][1], d->st.ps_f[102][2], d->st.ps_f[102][3]);
        }
    }
    /* Follow the temporal adaptation inputs when the tone-map probe is enabled. */
    static unsigned adapt_probe_draws;
    if (tone_probe_enabled && ps && ps->lib && ps->lib->bytecode_key == UINT64_C(0xae145d6cadc2b926) &&
        ++adapt_probe_draws % 30 == 0) {
        GLfloat v[2][4] = {{0}};
        GLenum status[2] = {0}, err[2] = {0};
        for (int i = 0; i < 2; ++i) {
            d3d_texture *t = (d3d_texture *)d->st.textures[10 + i];
            if (t && t->gl && t->target == GL_TEXTURE_2D) {
                GLint old_read = 0; GLuint fb = 0;
                glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &old_read);
                glGenFramebuffers(1, &fb);
                glBindFramebuffer(GL_READ_FRAMEBUFFER, fb);
                glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, t->gl, 0);
                status[i] = glCheckFramebufferStatus(GL_READ_FRAMEBUFFER);
                if (status[i] == GL_FRAMEBUFFER_COMPLETE)
                    glReadPixels((GLint)t->width / 2, (GLint)t->height / 2, 1, 1, GL_RGBA, GL_FLOAT, v[i]);
                err[i] = glGetError();
                glBindFramebuffer(GL_READ_FRAMEBUFFER, (GLuint)old_read);
                glDeleteFramebuffers(1, &fb);
            }
        }
        void_log("[gles-adapt] frame=%u status=%x,%x err=%x,%x input10=%g input11=%g c100=%g,%g,%g,%g c101=%g,%g,%g,%g", d->frame, status[0], status[1], err[0], err[1], v[0][0], v[1][0], d->st.ps_f[100][0], d->st.ps_f[100][1], d->st.ps_f[100][2], d->st.ps_f[100][3], d->st.ps_f[101][0], d->st.ps_f[101][1], d->st.ps_f[101][2], d->st.ps_f[101][3]);
    }
    static unsigned scene_probe_draws;
    if (tone_probe_enabled && ps && ps->lib && ps->lib->bytecode_key == UINT64_C(0xbbd2f62f47c9b06e) &&
        ++scene_probe_draws % 30 == 0) {
        d3d_texture *t = (d3d_texture *)d->st.textures[10];
        GLfloat v[4] = {0}; GLenum status = 0, err = 0;
        if (t && t->gl && t->target == GL_TEXTURE_2D) {
            GLint old_read = 0; GLuint fb = 0;
            glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &old_read);
            glGenFramebuffers(1, &fb);
            glBindFramebuffer(GL_READ_FRAMEBUFFER, fb);
            glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, t->gl, 0);
            status = glCheckFramebufferStatus(GL_READ_FRAMEBUFFER);
            if (status == GL_FRAMEBUFFER_COMPLETE)
                glReadPixels((GLint)t->width / 2, (GLint)t->height / 2, 1, 1, GL_RGBA, GL_FLOAT, v);
            err = glGetError();
            glBindFramebuffer(GL_READ_FRAMEBUFFER, (GLuint)old_read);
            glDeleteFramebuffers(1, &fb);
        }
        void_log("[gles-scene] frame=%u status=%x err=%x value=%g,%g,%g,%g", d->frame, status, err, v[0], v[1], v[2], v[3]);
    }
    /* POSITIONT vertices are already transformed: D3D9 runs no vertex shader
     * for them (Wine: use_vs() is false for a position_transformed
     * declaration), only the fixed-function pass-through. */
    if (vs && d3d_decl_element((const d3d_decl *)d->st.decl, 9, 0)) vs = NULL;
    if (ps && pass_kind(ps) & PASS_READS_DEPTH) light_before(d, primitive, start_vertex, vertex_count, indexed, base_vertex, start_index, up_vertices, up_stride);
    else if (scene_at) scene_before_draw(d);
    gl_targets targets = draw_targets(d);
    bind_draw_targets(d, &targets);
    shadow_draw(d);
    uint32_t viewport[4];
    ui_rect(d, d->st.viewport, viewport);
    if (d->st.rs[52]) { note_gl_stencil_use(); stencil_forget(fb_depth.tex); }
    uint32_t opened = pass_opened ? pass_open(d, &targets, ps) : 0;
    light_covers = (opened & PASS_COVERS) != 0;
    if (opened & PASS_NO_ALPHA) { pass_mask_held = d->st.rs[168]; d->st.rs[168] = 15; }
    apply_draw_state(d, targets.depth, viewport);
    /* Resolve synthetic scene bindings before selecting the sRGB variant. */
    const struct cdr_lib_shader *gamma_shader = (ps && ps->lib) ? ps->lib : NULL;
    int gamma_scene_slot = cdr_gamma_shader_unbound(gamma_shader, 0, d->st.textures[0] != NULL);
    int gamma_lut_slot = cdr_gamma_shader_unbound(gamma_shader, 1, d->st.textures[1] != NULL);
    void *gamma_saved = NULL;
    d3d_texture *gamma_tex = NULL;
    if (gamma_scene_slot) {
        gamma_tex = d3d_gamma_frame();
        if (!gamma_tex || !gamma_tex->gl || !gamma_tex->width || !gamma_tex->height
            || (gamma_tex->fmt && gamma_tex->fmt->depth) || gamma_texture_bound(d, gamma_tex))
            gamma_scene_slot = 0;
        else {
            gamma_saved = d->st.textures[0];
            d->st.textures[0] = gamma_tex;
        }
    }
    if ((gamma_scene_slot || gamma_lut_slot) && !gamma_fallback_logged) {
        gamma_fallback_logged = 1;
        void_log("[fx] gamma fallback scene=%ux%u lut=%s",
            gamma_scene_slot ? gamma_tex->width : 0, gamma_scene_slot ? gamma_tex->height : 0,
            gamma_lut_slot ? "identity" : "bound");
    }
    int attr_count;
    const int *attr_usage, *attr_index, *ps_types, *vs_types;
    uint32_t ps_samplers, vs_samplers;
    /* No shaders: the generated fixed-function pipeline. One shader: the
     * other half is generated inside d3d_shader_bind2. */
    if (!vs && !ps) {
        static int ff_usage[16], ff_index[16];
        if (!d3d_ff_bind(d, &attr_count, ff_usage, ff_index, &ps_samplers)) return 0;
        attr_usage = ff_usage;
        attr_index = ff_index;
        vs_samplers = 0;
    } else {
        int bound;
        do bound = d3d_shader_bind2(d, vs, ps, bgra_of, &attr_count, &attr_usage, &attr_index, &ps_samplers, &vs_samplers,
                                    &ps_types, &vs_types);
        while (!bound && (sun_variant_failed() || swap_variant_failed() || light_variant_failed() || fade_variant_failed()));
        if (!bound) {
            d3d_shader_failed_draw(primitive, (unsigned)indexed, vertex_count);
            if (gamma_scene_slot) d->st.textures[0] = gamma_saved;
            return 0;
        }
        float hx = viewport[2] ? 1.0f / (float)viewport[2] : 0.0f;
        float hy = viewport[3] ? 1.0f / (float)viewport[3] : 0.0f;
        int alpha_func = d->st.rs[15] ? (int)d->st.rs[25] : 8;
        d3d_shader_upload(d, hx, hy, alpha_func, (float)(d->st.rs[24] & 0xFF));
    }
    for (int s = 0; s < 16; ++s) if (ps_samplers & (1u << s)) {
        if (s == 1 && gamma_lut_slot) gamma_lut_bind((GLuint)s);
        else bind_texture(d, s, (GLuint)s);
    }
    for (int s = 0; s < 4; ++s) if (vs_samplers & (1u << s)) bind_texture(d, 16 + s, (GLuint)(16 + s));
    if (gamma_scene_slot) d->st.textures[0] = gamma_saved;
    if (depth_trace_remaining) depth_trace_draw(d, ps_samplers, vs_samplers, shader_tag(vs), shader_tag(ps));
    int color_repaired = snapshot_color_feedback(d, &targets, ps_samplers, vs_samplers);
    if (color_repaired < 0 || !repair_depth_feedback(d, &targets, ps_samplers, vs_samplers)) return 0;
    if (depth_trace_remaining) {
        audit_color_repairs += color_repaired;
        int depth_alias = 0, color_alias = 0;
        for (unsigned slot = 0; slot < 20; ++slot) {
            if (slot < 16 ? !(ps_samplers & (1u << slot)) : !(vs_samplers & (1u << (slot - 16)))) continue;
            GLuint storage = unit_storage[slot];
            if (!storage) continue;
            if (fb_depth_point && fb_depth_point != FB_UNKNOWN && fb_depth.tex == storage) depth_alias = 1;
            for (unsigned rt = 0; rt < 4; ++rt) {
                fb_attachment a = attachment_of(targets.color[rt]);
                if (a.tex == storage) color_alias = 1;
            }
        }
        audit_post_depth_aliases += depth_alias;
        audit_post_color_aliases += color_alias;
    }
    /* UP data */
    uint32_t up_bytes = 0, up_ring_at = 0;
    GLuint up_buffer = 0;
    if (up_vertices) {
        up_bytes = up_vertex_bytes ? up_vertex_bytes
                                   : up_draw_vertex_bytes(vertex_count, indexed, up_indices, up_index32, up_stride);
        /* UP data through the streaming ring: a glBufferData per draw made the Adreno driver
         * allocate (and later free) GPU memory with an ioctl each, a third of the frame's CPU
         * time in kernel calls on sprite- and particle-heavy scenes (UT3, 2026-11-04). */
        uint8_t *dst = ring_alloc(up_bytes, &up_ring_at);
        if (dst) {
            memcpy(dst, up_vertices, up_bytes);
            up_buffer = ring_buffer;
        } else {
            up_ring_at = 0;
            if (!up_vbo) glGenBuffers(1, &up_vbo);
            glBindBuffer(GL_ARRAY_BUFFER, up_vbo);
            d3d_gpumem_stream(up_vbo,up_bytes,1);
            glBufferData(GL_ARRAY_BUFFER, up_bytes, up_vertices, GL_STREAM_DRAW);
            up_buffer = up_vbo;
        }
    }
    uint32_t instances = (d->st.stream_freq[0] & 0x40000000u) ? (d->st.stream_freq[0] & 0x3FFFFFFFu) : 0;
    uint32_t first_vertex = 0, last_vertex = 0;
    int vertex_bounds = d3d_draw_vertex_bounds((d3d_buffer *)d->st.indices, up_indices, up_index32,
        start_vertex, vertex_count, indexed, base_vertex, start_index, &first_vertex, &last_vertex);
    if (vs_samplers & 1u) d3d_palette_mesh(d, vs ? vs->code_key : 0,
        first_vertex, last_vertex, vertex_bounds && !up_vertices && !up_indices && !instances);
    uint32_t stream_end[16] = {0}, stream_lo[16] = {0}, stream_bytes[16] = {0};
    const d3d_vertex_element *elements[16];
    int local_streams = 0;
    for (int i = 0; i < attr_count; ++i) {
        const d3d_vertex_element *e = elements[i] = find_element(d, attr_usage[i], attr_index[i]);
        if (!e || e->stream >= 16) continue;
        d3d_buffer *b = (d3d_buffer *)d->st.streams[e->stream];
        if (!b) continue;
        uint32_t end = e->offset + attr_bytes[e->type];
        if (end > stream_end[e->stream]) stream_end[e->stream] = end;
        if (d3d_buffer_local(b)) local_streams = 1;
    }
    int32_t draw_base = (int32_t)base_vertex;
    /* The local copies rebase the draw by a negative base, which needs a base-vertex draw. */
    local_streams = local_streams && base_vertex_native && !up_vertices && !up_indices && vertex_bounds &&
        draw_rebase(base_vertex, first_vertex, indexed, &draw_base);
    if (local_streams) for (unsigned stream = 0; stream < 16; ++stream) if (stream_end[stream]) {
        d3d_buffer *b = (d3d_buffer *)d->st.streams[stream];
        int instanced = instances && (d->st.stream_freq[stream] & 0x80000000u);
        if (!draw_stream_range(b->size, d->st.stream_offset[stream], d->st.stream_stride[stream], stream_end[stream],
            instanced ? 0 : first_vertex, instanced ? instances - 1u : last_vertex,
            &stream_lo[stream], &stream_bytes[stream])) { local_streams = 0; break; }
    }
    uint32_t sparse_bytes[16] = {0}, sparse_offsets[16] = {0};
    uint32_t sparse_count = local_streams && indexed ?
        draw_sparse_prepare(d, start_index, vertex_count, base_vertex, first_vertex, last_vertex,
                            instances, stream_end, stream_bytes, sparse_bytes, sparse_offsets) : 0;
    if (sparse_count) draw_base = 0;
    if (local_streams) memset(stream_ring, 0xFF, sizeof stream_ring);
    if (!local_streams) draw_base = (int32_t)base_vertex;
    /* Without base-vertex draws the base moves into the offsets of the per-vertex attributes. */
    int32_t folded_base = 0;
    if (!base_vertex_native && indexed && !up_indices && draw_base) { folded_base = draw_base; draw_base = 0; }
    else for (unsigned stream = 0; stream < 16; ++stream) if (stream_end[stream]) {
        d3d_buffer *b = (d3d_buffer *)d->st.streams[stream];
        if (sparse_count && sparse_bytes[stream]) {
            if (sparse_ring_at != UINT32_MAX) stream_ring[stream] = sparse_ring_at + sparse_offsets[stream];
            else draw_stream_upload(stream, sparse_bytes[stream], sparse_data + sparse_offsets[stream]);
            ++vb_upload_calls;
            vb_upload_bytes += sparse_bytes[stream];
            vb_upload_frame_bytes += sparse_bytes[stream];
        } else if (d3d_buffer_local(b)) {
            d3d_buffer_drawn(b, stream_bytes[stream]);
            draw_stream_upload(stream, stream_bytes[stream], (const uint8_t *)GPTR(BUF_RT(b)->rt_shadow) + stream_lo[stream]);
            ++vb_upload_calls;
            vb_upload_bytes += stream_bytes[stream];
            vb_upload_frame_bytes += stream_bytes[stream];

        }
    }
    uint32_t want = 0;
    vertex_layout *layout = vertex_layout_for(d, elements, attr_count, instances, up_vertices != NULL, up_stride);
    if (gl_lean) glBindVertexArray(layout ? layout->vao : vao);
    if (layout) {
        want = layout->enabled;
        uint32_t sent = 0;
        for (int i = 0; i < attr_count; ++i) {
            const d3d_vertex_element *e = elements[i];
            if (!(want & (1u << i))) { lean_attrib4f((GLuint)i, !e && attr_usage[i] == 10); continue; }
            unsigned s = e->stream;
            GLuint buffer = up_buffer;
            uintptr_t offset = up_ring_at;
            uint32_t stride = up_stride;
            if (!up_vertices || s) {
                d3d_buffer *b = (d3d_buffer *)d->st.streams[s];
                int instanced = instances && (d->st.stream_freq[s] & 0x80000000u);
                stride = d->st.stream_stride[s];
                if (local_streams && (d3d_buffer_local(b) || (sparse_count && !instanced))) {
                    int ring = stream_ring[s] != UINT32_MAX;
                    buffer = ring ? ring_buffer : stream_vbos[s];
                    offset = ring ? stream_ring[s] : 0;
                } else {
                    if (b->dirty_pages ? b->dirty_page_count : b->dirty_lo < b->dirty_hi)
                        buffer_flush_vertices(b, (uint64_t)d->st.stream_offset[s] + e->offset, stride, attr_bytes[e->type],
                            instanced ? 0 : first_vertex, instanced ? instances - 1u : last_vertex, instanced || vertex_bounds);
                    buffer = b->gl;
                    offset = (uintptr_t)b->gl_at + d->st.stream_offset[s];
                    b->arena_drawn = 1;
                    if (local_streams && !instanced) offset += (uintptr_t)first_vertex * stride;
                }
            }
            if (sent & (1u << s)) continue;
            sent |= 1u << s;
            if (layout->stream[s].buffer == buffer && layout->stream[s].offset == offset &&
                layout->stream[s].stride == (GLsizei)stride) continue;
            glBindVertexBuffer(s, buffer, (GLintptr)offset, (GLsizei)stride);
            layout->stream[s].buffer = buffer; layout->stream[s].offset = offset; layout->stream[s].stride = (GLsizei)stride;
        }
    }
    if (!attr_cache_ready) {
        for (int i = 0; i < 16; ++i) attr_cache[i].buffer = FB_UNKNOWN;
        attr_cache_ready = 1;
    }
    for (int i = 0; !layout && i < attr_count; ++i) {
        const d3d_vertex_element *e = elements[i];
        if (!e) {
            lean_attrib4f((GLuint)i, attr_usage[i] == 10);
            continue;
        }
        const attr_format *f = &attr_formats[e->type];
        uintptr_t offset;
        GLsizei stride;
        GLuint buffer;
        if (up_vertices && e->stream == 0) {
            buffer = up_buffer;
            offset = (uintptr_t)up_ring_at + e->offset;
            stride = (GLsizei)up_stride;
        } else {
            d3d_buffer *b = (d3d_buffer *)d->st.streams[e->stream];
            if (!b) { lean_attrib4f((GLuint)i, 0); continue; }
            int instanced = instances && (d->st.stream_freq[e->stream] & 0x80000000u);
            if (local_streams && (d3d_buffer_local(b) || (sparse_count && !instanced))) {
                if (stream_ring[e->stream] != UINT32_MAX) {
                    buffer = ring_buffer; offset = (uintptr_t)stream_ring[e->stream] + e->offset;
                } else {
                    buffer = stream_vbos[e->stream]; offset = e->offset;
                }
            } else {
                buffer_flush_vertices(b, (uint64_t)d->st.stream_offset[e->stream] + e->offset,
                    d->st.stream_stride[e->stream], attr_bytes[e->type],
                    instanced ? 0 : first_vertex, instanced ? instances - 1u : last_vertex,
                    instanced || vertex_bounds);
                buffer = b->gl;
                offset = (uintptr_t)b->gl_at + d->st.stream_offset[e->stream] + e->offset;
                b->arena_drawn = 1;
                if (local_streams && !instanced) offset += (uintptr_t)first_vertex * d->st.stream_stride[e->stream];
            }
            if (folded_base && !instanced)
                offset += (uintptr_t)((intptr_t)folded_base * (intptr_t)d->st.stream_stride[e->stream]);
            stride = (GLsizei)d->st.stream_stride[e->stream];
        }
        attr_state *c = &attr_cache[i];
        if (c->buffer != buffer || c->size != f->size || c->type != f->type || c->norm != f->norm || c->stride != stride ||
            c->offset != offset) {
            glBindBuffer(GL_ARRAY_BUFFER, buffer);
            glVertexAttribPointer((GLuint)i, f->size, f->type, f->norm, stride, (const void *)offset);
            c->buffer = buffer; c->size = f->size; c->type = f->type; c->norm = f->norm; c->stride = stride; c->offset = offset;
        }
        GLuint divisor = (instances && (d->st.stream_freq[e->stream] & 0x80000000u)) ? 1u : 0u;
        if (c->divisor != divisor) { glVertexAttribDivisor((GLuint)i, divisor); c->divisor = divisor; }
        want |= 1u << i;
    }
    for (int i = 0; !layout && i < 16; ++i) {
        uint32_t bit = 1u << i;
        if ((want & bit) && !(enabled_attribs & bit)) glEnableVertexAttribArray((GLuint)i);
        if (!(want & bit) && (enabled_attribs & bit)) glDisableVertexAttribArray((GLuint)i);
    }
    if (!layout) enabled_attribs = want;
    GLuint *element_held = layout ? &layout->element : &elem_buffer;
    GLuint trace_query = 0;
    int trace_draw = tracing(d);
    if (trace_draw) {
        /* The first vertex as the draw reads it, and the transform constants. */
        const d3d_vertex_element *pe = find_element(d, 0, 0);
        uint32_t index = start_vertex;
        if (indexed && !up_indices && d->st.indices) {
            d3d_buffer *ib = (d3d_buffer *)d->st.indices;
            index = ib->format == 102 ? MEM32(BUF_RT(ib)->rt_shadow + start_index * 4u) : MEM16(BUF_RT(ib)->rt_shadow + start_index * 2u);
            index += base_vertex;
        }
        float pos[4] = { 0, 0, 0, 0 };
        if (pe && pe->type <= 3) {
            const uint8_t *vb = NULL;
            uint32_t stride = 0;
            if (up_vertices && pe->stream == 0) { vb = (const uint8_t *)up_vertices; stride = up_stride; }
            else if (d->st.streams[pe->stream]) {
                d3d_buffer *b = (d3d_buffer *)d->st.streams[pe->stream];
                vb = (const uint8_t *)GPTR(BUF_RT(b)->rt_shadow + d->st.stream_offset[pe->stream]);
                stride = d->st.stream_stride[pe->stream];
            }
            if (vb) memcpy(pos, vb + (size_t)index * stride + pe->offset, 4u * (pe->type + 1u));
        }
        const float *c = &d->st.vs_f[0][0];
        void_log("[trace]   v%u pos (%g %g %g %g) usage %u type %d; c0 (%g %g %g %g) c1 (%g %g %g %g) c2 (%g %g %g %g) c3 (%g %g %g %g)",
            index, pos[0], pos[1], pos[2], pos[3], pe ? pe->usage : 99, pe ? pe->type : -1, c[0], c[1], c[2], c[3], c[4], c[5],
            c[6], c[7], c[8], c[9], c[10], c[11], c[12], c[13], c[14], c[15]);
        char tex[256];
        size_t tn = 0;
        tex[0] = 0;
        for (int s2 = 0; s2 < 8; ++s2) {
            d3d_texture *t = (d3d_texture *)d->st.textures[s2];
            if (t && (ps_samplers & (1u << s2)))
                tn += (size_t)snprintf(tex + tn, sizeof tex - tn, " s%d=%ux%u/%u", s2, t->width, t->height, t->format);
        }
        uint32_t ck = (g_icall_trace_idx - 1) & (ICALL_TRACE_SIZE - 1);
        {
            d3d_decl *dd = (d3d_decl *)d->st.decl;
            char dl[256];
            size_t dn = 0;
            dl[0] = 0;
            for (int i = 0; dd && i < dd->count && dn < sizeof dl - 24; ++i)
                dn += (size_t)snprintf(dl + dn, sizeof dl - dn, " %u.%u:t%u@%u", dd->elements[i].usage, dd->elements[i].usage_index,
                    dd->elements[i].type, dd->elements[i].offset);
            void_log("[trace]   decl%s (fvf %X, set vs %08X)", dl, d->st.fvf, shader_tag(d->st.vs));
        }
        void_log("[trace] draw from %08X prim %u count %u%s vs %08X ps %08X%s blend %u(%u,%u) z %u/%u/%u cull %u cw %X vp %u,%u %ux%u%s",
            g_icall_from[ck], primitive, vertex_count, indexed ? " indexed" : "", shader_tag(vs), shader_tag(ps), (!vs && !ps) ? " (ff)" : "",
            d->st.rs[27], d->st.rs[19], d->st.rs[20], d->st.rs[7], d->st.rs[14], d->st.rs[23], d->st.rs[22], d->st.rs[168],
            d->st.viewport[0], d->st.viewport[1], d->st.viewport[2], d->st.viewport[3], tex);
    }
    if (tracing(d)) {
        static int textures_traced;
        if (trace_textures && textures_traced < 24) {
            d3d_texture *tt = (d3d_texture *)d->st.textures[0];
            if (tt && tt->rtype == D3DRTYPE_TEXTURE) {
                ++textures_traced;
                if (tt->surfaces && tt->surfaces[0]) trace_dump(d, tt->surfaces[0], "stage 0 texture");
            }
        }
        if (vs || ps) d3d_shader_trace();
        if (!vs && !ps) {
            /* Fixed function: the declaration, stage 0 and the first vertices. */
            d3d_decl *decl = (d3d_decl *)d->st.decl;
            char line[512];
            size_t n = 0;
            for (int i = 0; decl && i < decl->count && n < sizeof line - 40; ++i)
                n += (size_t)snprintf(line + n, sizeof line - n, " [s%u+%u t%u u%u.%u]", decl->elements[i].stream,
                    decl->elements[i].offset, decl->elements[i].type, decl->elements[i].usage, decl->elements[i].usage_index);
            const uint32_t *t0 = d->st.tss[0], *t1 = d->st.tss[1];
            void_log("[trace]   ff decl%s fvf %X; ts0 op %u(%X,%X) a %u(%X,%X) tci %X ttf %X; ts1 op %u; lighting %u tf %08X",
                line, d->st.fvf, t0[1], t0[2], t0[3], t0[4], t0[5], t0[6], t0[11], t0[24], t1[1], d->st.rs[137], d->st.rs[60]);
            const uint8_t *vb = NULL;
            uint32_t stride = 0;
            if (up_vertices) { vb = (const uint8_t *)up_vertices; stride = up_stride; }
            else if (d->st.streams[0]) {
                d3d_buffer *b = (d3d_buffer *)d->st.streams[0];
                vb = (const uint8_t *)GPTR(BUF_RT(b)->rt_shadow + d->st.stream_offset[0]);
                stride = d->st.stream_stride[0];
            }
            static int textures_dumped;
            d3d_texture *t0tex = (d3d_texture *)d->st.textures[0];
            if (t0tex && textures_dumped++ < 2 && t0tex->rtype == D3DRTYPE_TEXTURE && t0tex->surfaces && t0tex->surfaces[0])
                trace_dump(d, t0tex->surfaces[0], "ff stage 0 texture");
            for (uint32_t v = 0; vb && v < 4 && v < vertex_count; ++v) {
                const uint32_t *w = (const uint32_t *)(vb + (size_t)(start_vertex + v) * stride);
                float f[8];
                memcpy(f, w, sizeof f);
                void_log("[trace]   v%u: %g %g %g %g | %08X %08X | %g %g", v, f[0], f[1], f[2], f[3], w[4], w[5], f[6], f[7]);
            }
        }
        GLint view[4], scissor[4], fb = 0, status = 0;
        GLfloat range[2];
        glGetIntegerv(GL_VIEWPORT, view);
        glGetIntegerv(GL_SCISSOR_BOX, scissor);
        glGetFloatv(GL_DEPTH_RANGE, range);
        glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &fb);
        status = (GLint)glCheckFramebufferStatus(GL_DRAW_FRAMEBUFFER);
        void_log("[trace]   gl viewport %d,%d %dx%d depth %g..%g scissor %s %d,%d %dx%d cull %d depth %d stencil %d blend %d fb %d status %04X",
            view[0], view[1], view[2], view[3], range[0], range[1], glIsEnabled(GL_SCISSOR_TEST) ? "on" : "off", scissor[0],
            scissor[1], scissor[2], scissor[3], glIsEnabled(GL_CULL_FACE), glIsEnabled(GL_DEPTH_TEST), glIsEnabled(GL_STENCIL_TEST),
            glIsEnabled(GL_BLEND), fb, status);
        GLint program = 0;
        glGetIntegerv(GL_CURRENT_PROGRAM, &program);
        GLint af = glGetUniformLocation((GLuint)program, "vpAlphaFunc"), ar = glGetUniformLocation((GLuint)program, "vpAlphaRef");
        GLint afv = -1;
        GLfloat arv = -1;
        if (af >= 0) glGetUniformiv((GLuint)program, af, &afv);
        if (ar >= 0) glGetUniformfv((GLuint)program, ar, &arv);
        void_log("[trace]   alpha test rs %u func %u ref %u; program vpAlphaFunc %d vpAlphaRef %g", d->st.rs[15], d->st.rs[25],
            d->st.rs[24], afv, arv);
        void_log("[trace]   depth bias %g slope %g format %u", u2f(d->st.rs[195]), u2f(d->st.rs[175]), d->ds ? d->ds->format : 0);
        if (debug_noalpha && af >= 0) glUniform1i(af, 8);
        raster_state_valid = 0;   /* Tracing can override the D3D raster state. */
        if (debug_nodepth) glDisable(GL_DEPTH_TEST);
        if (debug_nocull) glDisable(GL_CULL_FACE);
        if (trace_diff) {
            free(trace_before);
            trace_before = NULL;
            if (!trace_read_rt0(d, &trace_before, &trace_before_w, &trace_before_h)) { free(trace_before); trace_before = NULL; }
        }
        glGenQueries(1, &trace_query);
        glBeginQuery(GL_ANY_SAMPLES_PASSED, trace_query);
    }
    uint8_t pixel_before[4];
    uint32_t pixel_xy[2];
    int pixel_read = trace_pixel_read(d, targets.color[0], pixel_before, pixel_xy);
    if (d->frame == trace_pixel_frame && !pixel_read) ++trace_pixel_skipped;
    gpu_profile_begin(d->frame);
    GLenum mode = gl_mode(primitive);
    if ((opened & PASS_COVERS) && light_covers < 2) {
        GLenum old[2] = { GL_COLOR_ATTACHMENT0, GL_DEPTH_ATTACHMENT };
        int depth_too = targets.depth && fb_depth_point && d->st.rs[7] && d->st.rs[14] &&
            !(pass_kind(ps) & PASS_READS_DEPTH) && covers_target(d, targets.depth);
        glInvalidateFramebuffer(GL_FRAMEBUFFER, depth_too ? 2 : 1, old);
    }
    if (gl_lean) glBindVertexArray(layout ? layout->vao : vao);   /* a trace or resolve above may have changed it */
    extern int d3d_program_fresh;          /* d3d9_shader.c */
    uint64_t fresh_start = d3d_program_fresh ? void_perf_now_ns() : 0;
    if (indexed) {
        if (up_indices) {
            uint32_t index_bytes = vertex_count * (up_index32 ? 4u : 2u), index_at = 0;
            uint8_t *dst = ring_alloc(index_bytes, &index_at);
            GLuint element = ring_buffer;
            if (dst) memcpy(dst, up_indices, index_bytes);
            else {
                index_at = 0;
                if (!up_ibo) glGenBuffers(1, &up_ibo);
                element = up_ibo;
            }
            if (*element_held != element) { glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, element); *element_held = element; }
            if (!dst) { d3d_gpumem_stream(up_ibo,index_bytes,1); glBufferData(GL_ELEMENT_ARRAY_BUFFER, index_bytes, up_indices, GL_STREAM_DRAW); }
            glDrawElements(mode, (GLsizei)vertex_count, up_index32 ? GL_UNSIGNED_INT : GL_UNSIGNED_SHORT,
                           (const void *)(uintptr_t)index_at);
        } else {
            d3d_buffer *ib = (d3d_buffer *)d->st.indices;
            if (!ib) { void_log("[gl] indexed draw without an index buffer"); return 0; }
            uint64_t index_lo = (uint64_t)start_index * (ib->format == 102 ? 4u : 2u);
            uint64_t index_hi = index_lo + (uint64_t)vertex_count * (ib->format == 102 ? 4u : 2u);
            GLuint element = ib->gl;
            const void *repaired = NULL;
            if (mode == GL_TRIANGLES && vs && (vs_samplers & 5u) && vertex_bounds &&
                !instances && !up_vertices && index_hi <= ib->size)
                repaired = d3d_debris_indices(d, vs->code_key, vs_samplers, base_vertex,
                    start_index, vertex_count, first_vertex, last_vertex, sparse_count ? sparse_indices : NULL);
            int compact = repaired || sparse_count || (d3d_buffer_local(ib) && index_hi <= ib->size);
            uint32_t compact_at = 0;
            if (compact) {
                const void *data = repaired ? repaired : sparse_count ? (const void *)sparse_indices :
                    (const uint8_t *)GPTR(BUF_RT(ib)->rt_shadow) + index_lo;
                uint32_t size = sparse_count ? vertex_count * 4u : (uint32_t)(index_hi - index_lo);
                if (!sparse_count && d3d_buffer_local(ib)) d3d_buffer_drawn(ib, size);
                uint8_t *dst = ring_alloc(size, &compact_at);
                if (dst) {
                    memcpy(dst, data, size);
                    element = ring_buffer;
                } else {
                    compact_at = 0;
                    draw_buffer_upload(&up_ibo, size, data);
                    element = up_ibo;
                }
            } else {
                if (index_hi <= ib->size) d3d_buffer_flush_range(ib, (uint32_t)index_lo, (uint32_t)index_hi);
                else d3d_buffer_flush(ib);
                element = ib->gl;                  /* the flush may have moved it (d3d9_glarena.inc) */
                ib->arena_drawn = 1;
            }
            if (*element_held != element) { glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, element); *element_held = element; }
            int i32 = sparse_count || ib->format == 102;
            const void *ptr = (const void *)(uintptr_t)(compact ? compact_at : ib->gl_at + start_index * (i32 ? 4u : 2u));
            if (!base_vertex_native) {
                GLenum type = i32 ? GL_UNSIGNED_INT : GL_UNSIGNED_SHORT;
                if (instances) glDrawElementsInstanced(mode, (GLsizei)vertex_count, type, ptr, (GLsizei)instances);
                else glDrawElements(mode, (GLsizei)vertex_count, type, ptr);
            } else if (instances)
                draw_instanced_bv_fn(mode, (GLsizei)vertex_count, i32 ? GL_UNSIGNED_INT : GL_UNSIGNED_SHORT, ptr,
                    (GLsizei)instances, draw_base);
            else if (vertex_bounds) {
                /* GL ranges describe raw indices, before base-vertex rebasing. */
                GLuint lo = sparse_count ? 0 : first_vertex - base_vertex;
                GLuint hi = sparse_count ? sparse_count - 1u : last_vertex - base_vertex;
                draw_range_bv_fn(mode, lo, hi, (GLsizei)vertex_count,
                    i32 ? GL_UNSIGNED_INT : GL_UNSIGNED_SHORT, ptr, draw_base);
            }
            else
                draw_bv_fn(mode, (GLsizei)vertex_count, i32 ? GL_UNSIGNED_INT : GL_UNSIGNED_SHORT, ptr, draw_base);
        }
    } else {
        GLint draw_start = local_streams ? 0 : (GLint)start_vertex;
        if (instances) glDrawArraysInstanced(mode, draw_start, (GLsizei)vertex_count, (GLsizei)instances);
        else glDrawArrays(mode, draw_start, (GLsizei)vertex_count);
    }
    if (fresh_start) {
        /* The driver may finish a program at its first draw. */
        d3d_program_fresh = 0;
        void_perf_add(VOID_PERF_FIRST_DRAW, void_perf_now_ns() - fresh_start, 0);
    }
    lean_after_draw(want);
    if (drawid_enabled && drawid_selected(d->frame) && drawid_seq &&
        drawid_seq - 1 >= drawid_progress_first && drawid_seq - 1 <= drawid_progress_last)
        drawid_capture(d, targets.color[0], "draw", drawid_seq - 1);
    /* A pixel read can drain the error flag, so check traced draws first. */
    GLenum e = (trace_draw || d->frame == trace_pixel_frame || depth_trace_remaining) ? glGetError() : GL_NO_ERROR;
    if (pixel_read) {
        uint8_t after[4];
        uint32_t xy[2];
        int read_ok = trace_pixel_read(d, targets.color[0], after, xy);
        ++trace_pixel_draws;
        if (read_ok && memcmp(pixel_before, after, sizeof after)) {
            ++trace_pixel_changes;
            d3d_surface *s = targets.color[0];
            void_log("[pixel-trace] draw=%u shaders=%08X/%08X prim=%u count=%u target=%ux%u gl=%u,%u rgba=%u,%u,%u,%u -> %u,%u,%u,%u",
                trace_pixel_draws, shader_tag(vs), shader_tag(ps), primitive, vertex_count, s->width, s->height, xy[0], xy[1],
                pixel_before[0], pixel_before[1], pixel_before[2], pixel_before[3], after[0], after[1], after[2], after[3]);
        }
    }
    for (int i = 0; i < 4; ++i) surface_written(targets.color[i]);
    if (d->st.rs[7] && d->st.rs[14]) surface_written(targets.depth);
    /* GL errors stay set until read: present checks once per frame, a traced
     * draw at once (a per-draw glGetError is a driver entry ~430 times a frame). */
    if (e) {
        raster_state_valid = 0;
        static int warned;
        if (warned++ < 20) void_log("[gl] draw error %04X (prim %u count %u indexed %d)", e, primitive, vertex_count, indexed);
    }
    if (trace_query) {
        glEndQuery(GL_ANY_SAMPLES_PASSED);
        GLuint passed = 0;
        glGetQueryObjectuiv(trace_query, GL_QUERY_RESULT, &passed);
        glDeleteQueries(1, &trace_query);
        GLint program = 0;
        glGetIntegerv(GL_CURRENT_PROGRAM, &program);
        void_log("[trace]   samples passed: %s (program %d, error %04X)", passed ? "yes" : "NONE", program, e);
        uint8_t *after = NULL;
        uint32_t w = 0, h = 0;
        if (trace_before && trace_read_rt0(d, &after, &w, &h) && w == trace_before_w && h == trace_before_h) {
            uint32_t changed = 0, x0 = w, y0 = h, x1 = 0, y1 = 0;
            double sum_before = 0, sum_after = 0;
            for (uint32_t y = 0; y < h; ++y)
                for (uint32_t x = 0; x < w; ++x) {
                    const uint8_t *a = trace_before + 4 * ((size_t)y * w + x), *b = after + 4 * ((size_t)y * w + x);
                    if (a[0] != b[0] || a[1] != b[1] || a[2] != b[2]) {
                        ++changed;
                        sum_before += a[0] + a[1] + a[2];
                        sum_after += b[0] + b[1] + b[2];
                        if (x < x0) x0 = x;
                        if (y < y0) y0 = y;
                        if (x > x1) x1 = x;
                        if (y > y1) y1 = y;
                    }
                }
            if (changed)
                void_log("[trace]   changed %u px in (%u,%u)-(%u,%u), mean rgb %.1f -> %.1f", changed, x0, y0, x1, y1,
                    sum_before / (3.0 * changed), sum_after / (3.0 * changed));
            else
                void_log("[trace]   changed nothing");
        }
        free(after);
    }
    note_post_promotion_draw(d);
    return 1;
}

typedef struct {
    uint32_t primitive, start_vertex, vertex_count, prim_count, base_vertex, start_index, min_index;
    int indexed, up_index32, up_vertices, up_indices;
    uint32_t up_stride, up_vertex_bytes;
} draw_args;

/* The states pass_open replaced belong to one draw. */
static int gl_draw_once(d3d_device *d, uint32_t primitive, uint32_t start_vertex, uint32_t vertex_count,
    uint32_t prim_count, int indexed, uint32_t base_vertex, uint32_t start_index, uint32_t min_index,
    const void *up_vertices, uint32_t up_stride, uint32_t up_vertex_bytes, const void *up_indices, int up_index32)
{
    int drawn = gl_draw(d, primitive, start_vertex, vertex_count, prim_count, indexed, base_vertex, start_index, min_index,
        up_vertices, up_stride, up_vertex_bytes, up_indices, up_index32);
    if (pass_mask_held) { d->st.rs[168] = pass_mask_held; pass_mask_held = 0; }
    if (light_shifted) light_after(d, drawn);
    return drawn;
}

#include "d3d9_glcards.inc"

static void run_draw(void *args)
{
    const draw_args *a = (const draw_args *)args;
    const uint8_t *data = (const uint8_t *)(a + 1);
    gl_draw_card(RDEV, a->primitive, a->start_vertex, a->vertex_count, a->prim_count, a->indexed, a->base_vertex,
        a->start_index, a->min_index, a->up_vertices ? data : NULL, a->up_stride, a->up_vertex_bytes,
        a->up_indices ? data + ((a->up_vertex_bytes + 15u) & ~15u) : NULL, a->up_index32);
}

/* Between two draws of a chain the game locks and fills the vertex buffer of its next quad: that only marks bytes,
 * which the next draw from this buffer uploads. Everything else may look at the textures or change GL. */
extern void (*const d3d_buffer_lock_record)(void *), (*const d3d_buffer_unlock_record)(void *);
int d3d_gl_chain_waits(void (*fn)(void *))
{
    return fn == run_draw || fn == d3d_buffer_lock_record || fn == d3d_buffer_unlock_record;
}

/* The end of a frame is only noted (d3d9_glpost.inc): 1 = this record may run, it looks after that itself; 2 = it may run
 * once no draw waits; 0 = the textures left out must be made first. */
static void run_clear(void *args);
static void run_blit(void *args);
static void run_present(void *args);
int d3d_resource_record_apart(void (*fn)(void *));
int d3d_resource_record_quiet(void (*fn)(void *));
int d3d_gl_card_waits(void (*fn)(void *))
{
    return fn == run_draw || fn == run_clear || fn == run_blit || fn == run_present || d3d_resource_record_quiet(fn);
}
int d3d_gl_post_waits(void (*fn)(void *))
{
    return fn == run_draw || fn == run_clear || fn == run_blit ? 1 : fn == run_present || fn == run_present_interval || fn == run_ui_pass ? 2 :
        d3d_resource_record_apart(fn);
}

int d3d_gl_draw(d3d_device *d, uint32_t primitive, uint32_t start_vertex, uint32_t vertex_count,
    uint32_t prim_count, int indexed, uint32_t base_vertex, uint32_t start_index, uint32_t min_index,
    const void *up_vertices, uint32_t up_stride, const void *up_indices, int up_index32)
{
    if (d3d_rt_executing())
        return gl_draw_card(d, primitive, start_vertex, vertex_count, prim_count, indexed, base_vertex, start_index,
                       min_index, up_vertices, up_stride, 0, up_indices, up_index32);
    uint32_t vertex_bytes = 0, index_bytes = 0;
    if (up_vertices) {
        vertex_bytes = up_draw_vertex_bytes(vertex_count, indexed, up_indices, up_index32, up_stride);
        if (indexed && up_indices) index_bytes = vertex_count * (up_index32 ? 4u : 2u);
    }
    d3d_rt_sync_state(d);
    draw_args *a = (draw_args *)d3d_rt_begin(run_draw, (uint32_t)sizeof *a + ((vertex_bytes + 15u) & ~15u) + index_bytes);
    *a = (draw_args){ primitive, start_vertex, vertex_count, prim_count, base_vertex, start_index, min_index,
                      indexed, up_index32, up_vertices != NULL, up_indices != NULL && index_bytes, up_stride, vertex_bytes };
    uint8_t *data = (uint8_t *)(a + 1);
    if (vertex_bytes) memcpy(data, up_vertices, vertex_bytes);
    if (index_bytes) memcpy(data + ((vertex_bytes + 15u) & ~15u), up_indices, index_bytes);
    d3d_rt_commit();
    uint64_t at = d3d_rt_position();
    if (at) {
        for (int i = 0; i < 16; ++i) if (d->st.streams[i]) d3d_buffer_read_by((d3d_buffer *)d->st.streams[i], at);
        if (d->st.indices) d3d_buffer_read_by((d3d_buffer *)d->st.indices, at);
    }
    return 1;
}

/* ---------------------------------------------------------------- clear */
void d3d_gl_clear_rects(d3d_device *d, uint32_t count, const int32_t *rects, uint32_t flags, uint32_t color, float z,
    uint32_t stencil)
{
    if (cdr_renderer_is_vulkan()) {
        cdr_vk_clear(d, count, rects, flags, color, z, stencil);
        return;
    }
    if (card_clear(d, count, rects, flags, color, z, stencil)) return;
    post_before_clear(d, count, flags);
    gl_targets targets = draw_targets(d);
    int undersized = undersized_depth(&targets);
    if (undersized && (flags & 1u) && (flags & 6u)) {
        /* Clear colour at full size, then restore depth for its own clear. */
        d3d_gl_clear_rects(d, count, rects, flags & ~6u, color, z, stencil);
        d3d_gl_clear_rects(d, count, rects, flags & ~1u, color, z, stencil);
        return;
    }
    if (drawid_enabled && drawid_selected(d->frame))
        fprintf(drawid_file,"[drawid] CLEAR f=%u before=%u flags=%u color=%08X z=%g rt=%ux%u:%u\n",
            d->frame,drawid_frame==d->frame ? drawid_seq : 0,flags,color,z,
            d->rt[0]?d->rt[0]->width:0,d->rt[0]?d->rt[0]->height:0,d->rt[0]?d->rt[0]->format:0);
    if ((flags & 4u) || d->st.rs[52]) note_gl_stencil_use();
    raster_state_valid = 0;
    bind_draw_targets_mode(d, &targets, undersized ? (flags & 6u) != 0 : d->st.rs[7] || d->st.rs[52]);
    /* D3D Clear writes the supplied encoded value, independent of SRGBWRITE. */
    if (srgb_write_control) glDisable(GL_FRAMEBUFFER_SRGB_EXT);
    if (tracing(d)) void_log("[trace] clear flags %X color %08X z %g stencil %u rects %u", flags, color, z, stencil, count);
    GLbitfield mask = 0;
    int gbuffer = pass_opened && (flags & 3u) == 2u && !count && d->rt[1] && gbuffer_frame != d->frame + 1 && (pass_opt() & 1) &&
        !undersized && covers_target(d, targets.color[0]);
    if (gbuffer) { flags |= 1u; color = gles_pass_opt & 8 ? 0xFFFF00FFu : 0; }
    if (d->rt[1]) gbuffer_frame = d->frame + 1;
    int opened = pass_opened;
    pass_opened = 0;
    if ((flags & 1u) && d->rt[0]) {
        mask |= GL_COLOR_BUFFER_BIT;
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        if (color_maski_fn) for (int i = 1; i < 4; ++i) color_maski_fn((GLuint)i, GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        glClearColor(((color >> 16) & 255) / 255.0f, ((color >> 8) & 255) / 255.0f, (color & 255) / 255.0f, (color >> 24) / 255.0f);
    }
    if ((flags & 2u) && d->ds) { mask |= GL_DEPTH_BUFFER_BIT; glDepthMask(GL_TRUE); glClearDepthf(z); }
    int unused_stencil = gles_stencil_clear() && (flags & 2u) && d->ds && d->ds->fmt && d->ds->fmt->stencil && !gl_stencil_used;
    if (((flags & 4u) || unused_stencil) && d->ds && d->ds->fmt && d->ds->fmt->stencil) {
        mask |= GL_STENCIL_BUFFER_BIT;
        glStencilMask(0xFF);
        glClearStencil((GLint)((flags & 4u) ? stencil : 0));
    }
    if (!mask) return;
    int cleared = 0;
    /* The cleared area is the viewport, narrowed by the scissor and rects. */
    int vx = (int)d->st.viewport[0], vy = (int)d->st.viewport[1];
    int vx2 = vx + (int)d->st.viewport[2], vy2 = vy + (int)d->st.viewport[3];
    if (d->st.rs[174]) {
        int sx = (int)d->st.scissor[0], sy = (int)d->st.scissor[1];
        int sx2 = sx + (int)d->st.scissor[2], sy2 = sy + (int)d->st.scissor[3];
        if (sx > vx) vx = sx;
        if (sy > vy) vy = sy;
        if (sx2 < vx2) vx2 = sx2;
        if (sy2 < vy2) vy2 = sy2;
    }
    if (mask & GL_STENCIL_BUFFER_BIT) stencil_cleared(targets.depth, flags & 4u ? stencil : 0,
        (!count || !rects) && vx <= 0 && vy <= 0 && vx2 >= (int)d->ds->width && vy2 >= (int)d->ds->height);
    glEnable(GL_SCISSOR_TEST);
    if (!count || !rects) {
        if (vx2 > vx && vy2 > vy) {
            if (!shadow_clear(targets.depth, opened, mask, flags, z, stencil, vx, vy, vx2, vy2)) {
                ui_scissor(d, vx, vy, vx2 - vx, vy2 - vy);
                glClear(mask);
            }
            cleared = 1;
        }
    } else {
        for (uint32_t i = 0; i < count; ++i) {
            int x1 = rects[4 * i], y1 = rects[4 * i + 1];
            int x2 = rects[4 * i + 2], y2 = rects[4 * i + 3];
            if (x1 < vx) x1 = vx;
            if (y1 < vy) y1 = vy;
            if (x2 > vx2) x2 = vx2;
            if (y2 > vy2) y2 = vy2;
            if (x2 <= x1 || y2 <= y1) continue;
            ui_scissor(d, x1, y1, x2 - x1, y2 - y1);
            glClear(mask);
            cleared = 1;
        }
    }
    glDisable(GL_SCISSOR_TEST);
    if (mask & GL_STENCIL_BUFFER_BIT) glStencilMask(d->st.rs[59]);
    if (unused_stencil && cleared) {
        static int logged;
        if (!logged) {
            logged = 1;
            void_log("[gl] depth clears also clear the unused stencil");
        }
    }
    if (cleared) {
        if (flags & 1u) targets_written(d);
        if (flags & 2u) surface_written(ui_surface(d, d->ds));
    }
}

typedef struct { uint32_t count, flags, color, stencil; float z; } clear_args;

static void run_clear(void *args)
{
    const clear_args *a = (const clear_args *)args;
    d3d_gl_clear_rects(RDEV, a->count, a->count ? (const int32_t *)(a + 1) : NULL, a->flags, a->color, a->z, a->stencil);
}

void d3d_gl_clear(d3d_device *d, uint32_t count, uint32_t rects, uint32_t flags, uint32_t color, float z, uint32_t stencil)
{
    uint32_t n = rects ? count : 0;
    d3d_rt_sync_state(d);
    clear_args *a = (clear_args *)d3d_rt_begin(run_clear, (uint32_t)sizeof *a + 16u * n);
    *a = (clear_args){ n, flags, color, stencil, z };
    int32_t *r = (int32_t *)(a + 1);
    for (uint32_t i = 0; i < 4 * n; ++i) r[i] = (int32_t)MEM32(rects + 4 * i);
    d3d_rt_commit();
}

/* -------------------------------------------------------- blits and reads */
/* Keep StretchRect scene coordinates identical for both rendering backends. */
static d3d_surface *blit_surface(d3d_device *dev, d3d_surface *surface,
    const uint32_t **rect, uint32_t scaled[4])
{
    d3d_surface *target = dev ? ui_surface(dev, surface) : surface;
    if (target != surface) {
        for (int i = 0; i < 4; ++i) scaled[i] = (uint32_t)lround((double)(int32_t)(*rect)[i] *
            (i & 1 ? (double)target->height / surface->height : (double)target->width / surface->width));
        *rect = scaled;
    }
    return target;
}

/* ---- the frame's last copy ----
 * The game ends a frame with a full copy of its picture into the back buffer, and the window pass would only sample
 * that copy. It is held back: Present samples the source, any other record makes the copy first (d3d9_thread.c).
 * With D3DSWAPEFFECT_DISCARD nothing may rely on the back buffer after Present. */
int d3d_gl_blit_held;
static _Atomic int blit_hold_off;
static uint64_t held_blits_shown, held_blits_made;
static struct { d3d_surface *src, *dst; uint32_t sr[4], dr[4], filter; } held_blit;
static void gl_blit(d3d_surface *src, const uint32_t *sr, d3d_surface *dst, const uint32_t *dr, uint32_t filter);

/* GetFrontBufferData reads the back buffer: a game that does so gets real copies from then on. */
void d3d_gl_front_buffer_read(void) { atomic_store(&blit_hold_off, 1); }

static int covers_surface(const uint32_t *r, const d3d_surface *s)
{
    return !r[0] && !r[1] && r[2] == s->width && r[3] == s->height;
}

static int hold_blit(d3d_device *d, d3d_surface *src, const uint32_t *sr, d3d_surface *dst, const uint32_t *dr, uint32_t filter)
{
    if ((pass_opt() & 12) != 4 || !d || dst != d->backbuffer || src == dst || !d3d_rt_threaded() || !window_mode || atomic_load(&blit_hold_off) ||
        d->pp[6] != 1 || scene_phase || scene_promoted || scene_color || dst->multisample || src->multisample || src->format != dst->format ||
        src->width != dst->width || src->height != dst->height || !covers_surface(sr, src) || !covers_surface(dr, dst) ||
        tracing(d) || dump_every || drawid_enabled) return 0;
    fb_attachment from = attachment_of(src);
    if (!from.tex || from.target != GL_TEXTURE_2D || from.level) return 0;
    held_blit.src = src; held_blit.dst = dst; held_blit.filter = filter;
    memcpy(held_blit.sr, sr, sizeof held_blit.sr);
    memcpy(held_blit.dr, dr, sizeof held_blit.dr);
    d3d_gl_blit_held = 1;
    return 1;
}

void d3d_gl_make_held_blit(void)
{
    if (!d3d_gl_blit_held) return;
    gl_blit(held_blit.src, held_blit.sr, held_blit.dst, held_blit.dr, held_blit.filter);
    d3d_gl_blit_held = 0;
    ++held_blits_made;
}

static void gl_blit(d3d_surface *src, const uint32_t *sr, d3d_surface *dst, const uint32_t *dr, uint32_t filter)
{
    if (drawid_enabled && drawid_selected(RDEV->frame))
        fprintf(drawid_file,"[drawid] BLIT f=%u before=%u src=%ux%u:%u dst=%ux%u:%u\n",
            RDEV->frame,drawid_frame==RDEV->frame ? drawid_seq : 0,
            src->width,src->height,src->format,dst->width,dst->height,dst->format);
    if (!d3d_gl_blit_held) note_gamma_frame(src, sr, dst, dr);
    if (cdr_renderer_is_vulkan()) {
        uint32_t source_rect[4], target_rect[4];
        d3d_surface *source = src, *target = dst;
        if (cdr_vk_blit_redirect_enabled()) {
            source = blit_surface(RDEV, src, &sr, source_rect);
            target = blit_surface(RDEV, dst, &dr, target_rect);
            cdr_vk_note_blit_redirect(src, source, dst, target);
        }
        cdr_vk_blit(source, sr, target, dr, filter);
        return;
    }
    card_end();
    if (post_blit(src, sr, dst, dr, filter)) return;
    if (!d3d_gl_blit_held && hold_blit(RDEV, src, sr, dst, dr, filter)) return;
    raster_state_valid = 0;
    d3d_gl_settle_errors();
    if (tracing(RDEV)) {
        GLboolean cm[4];
        glGetBooleanv(GL_COLOR_WRITEMASK, cm);
        void_log("[trace] blit %ux%u fmt %u (%u,%u,%u,%u) -> %ux%u fmt %u (%u,%u,%u,%u) colour mask was %d%d%d%d", src->width,
            src->height, src->format, sr[0], sr[1], sr[2], sr[3], dst->width, dst->height, dst->format, dr[0], dr[1], dr[2], dr[3],
            cm[0], cm[1], cm[2], cm[3]);
        trace_dump(RDEV, src, "blit source");
    }
    if (!read_fbo) { glGenFramebuffers(1, &read_fbo); glGenFramebuffers(1, &draw_fbo); }
    int depth = src->fmt && src->fmt->depth;
    GLenum attachment = depth ? depth_attachment(src) : GL_COLOR_ATTACHMENT0;
    /* A destination the main framebuffer holds is written through it: Mali
     * keeps a clear of that framebuffer pending as the load operation of
     * its render pass and resolves it when the pass ends, after - and over -
     * writes made through other framebuffers (Mali-G76 r26p0). */
    d3d_device *dev = RDEV;
    int slot = -1;
    if (dev) {
        if (depth) slot = dev->ds == dst ? 4 : -1;
        else for (int i = 0; i < 4; ++i) if (dev->rt[i] == dst) slot = i;
    }
    uint32_t source_rect[4], target_rect[4];
    src = blit_surface(dev, src, &sr, source_rect);
    dst = blit_surface(dev, dst, &dr, target_rect);
    if (dst->multisample) {
        multisample_copy(src, sr, dst, dr, filter);
        surface_written(dst);
        return;
    }
    src = multisample_resolve(src, 0);
    if (src == &effect_neutral[0] || src == &effect_neutral[1]) return;
    if (scene_phase == -1 && dev && dst == dev->backbuffer) {
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, fbo);
        attach(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, dst);
        fb_color[0].tex = FB_UNKNOWN;
        GLenum buffer = GL_COLOR_ATTACHMENT0;
        glDrawBuffers(1, &buffer);
        fb_depth = (fb_attachment){0};
        fb_depth_point = 0;
        fb_depth_w = fb_depth_h = 0;
        fb_buf_count = -1;
    } else if (slot >= 0) {
        gl_targets targets = draw_targets(dev);
        if (undersized_depth(&targets)) bind_draw_targets_mode(dev, &targets, depth);
        else bind_draw_targets(dev, &targets);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, fbo);
        if (slot < 4) {
            GLenum bufs[4] = { GL_NONE, GL_NONE, GL_NONE, GL_NONE };
            bufs[slot] = GL_COLOR_ATTACHMENT0 + (GLenum)slot;
            glDrawBuffers(slot + 1, bufs);
            fb_buf_count = -1;
        }
    } else {
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, draw_fbo);
        attach(GL_DRAW_FRAMEBUFFER, depth ? depth_attachment(dst) : GL_COLOR_ATTACHMENT0, dst);
    }
    glBindFramebuffer(GL_READ_FRAMEBUFFER, read_fbo);
    attach_read(attachment, src);
    glDisable(GL_SCISSOR_TEST);
    /* StretchRect is a storage copy, independent of the current draw state. */
    if (srgb_write_control) glDisable(GL_FRAMEBUFFER_SRGB_EXT);
    /* StretchRect ignores the write masks; some GL drivers apply them to
     * blits. The next draw re-applies the D3D masks. */
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glDepthMask(GL_TRUE);
    glStencilMask(0xFF);
    GLbitfield mask = depth ? (GL_DEPTH_BUFFER_BIT | (src->fmt->stencil ? GL_STENCIL_BUFFER_BIT : 0)) : GL_COLOR_BUFFER_BIT;
    if ((pass_opt() & 10) == 2 && !depth && slot < 0 && scene_phase != -1 && src != dst && !dr[0] && !dr[1] &&
        dr[2] == dst->width && dr[3] == dst->height) {
        GLenum old = GL_COLOR_ATTACHMENT0;
        glInvalidateFramebuffer(GL_DRAW_FRAMEBUFFER, 1, &old);
    }
    glBlitFramebuffer((GLint)sr[0], (GLint)sr[1], (GLint)sr[2], (GLint)sr[3], (GLint)dr[0], (GLint)dr[1], (GLint)dr[2], (GLint)dr[3],
        mask, (!depth && filter >= 2) ? GL_LINEAR : GL_NEAREST);
    if (depth) stencil_forget(attachment_of(dst).tex);
    pass_opened = 0;
    surface_written(dst);
    GLenum e = glGetError();
    if (e) {
        GLenum read_status = glCheckFramebufferStatus(GL_READ_FRAMEBUFFER), draw_status = glCheckFramebufferStatus(GL_DRAW_FRAMEBUFFER);
        GLint read_buffer = 0, draw_buffer = 0;
        glGetIntegerv(GL_READ_BUFFER, &read_buffer);
        glGetIntegerv(GL_DRAW_BUFFER0, &draw_buffer);
        GLint samples = 0, encoding = 0, component = 0;
        glGetIntegerv(GL_SAMPLE_BUFFERS, &samples);
        glGetFramebufferAttachmentParameteriv(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_FRAMEBUFFER_ATTACHMENT_COLOR_ENCODING, &encoding);
        glGetFramebufferAttachmentParameteriv(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_FRAMEBUFFER_ATTACHMENT_COMPONENT_TYPE, &component);
        void_log("[gl] StretchRect %ux%u fmt %u -> %ux%u fmt %u error %04X mask %04X fbo %04X/%04X buffers %04X/%04X samples %d encoding %04X component %04X",
            src->width, src->height, src->format, dst->width, dst->height, dst->format, e, mask,
            read_status, draw_status, read_buffer, draw_buffer, samples, encoding, component);
    }
    if (tracing(RDEV)) {
        GLenum rs = glCheckFramebufferStatus(GL_READ_FRAMEBUFFER), ds = glCheckFramebufferStatus(GL_DRAW_FRAMEBUFFER);
        GLint rb = 0, db = 0;
        glGetIntegerv(GL_READ_BUFFER, &rb);
        glGetIntegerv(GL_DRAW_BUFFER0, &db);
        void_log("[trace]   blit read fb %04X buffer %04X, draw fb %04X buffer %04X", rs, rb, ds, db);
        trace_dump(RDEV, dst, "blit result");
    }
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    RDEV->fbo_dirty = 1;
}

typedef struct { d3d_surface *src, *dst; uint32_t sr[4], dr[4], filter; } blit_args;
static void run_blit(void *args)
{
    const blit_args *a = (const blit_args *)args;
    gl_blit(a->src, a->sr, a->dst, a->dr, a->filter);
}

void d3d_gl_blit(d3d_surface *src, const uint32_t *sr, d3d_surface *dst, const uint32_t *dr, uint32_t filter)
{
    d3d_lockshadow_invalidate(dst ? dst->container : NULL);
    if (d3d_rt_executing()) { gl_blit(src, sr, dst, dr, filter); return; }
    if (g_d3d_device) d3d_rt_sync_state(g_d3d_device);
    blit_args a = { src, dst, { sr[0], sr[1], sr[2], sr[3] }, { dr[0], dr[1], dr[2], dr[3] }, filter };
    d3d_rt_call(run_blit, &a, sizeof a);
}

/* Logical RGBA of rect (x0, y0, x1, y1) of a GPU surface: storage rows are
 * D3D rows, so the rect reads unchanged. Returns 0 if GL cannot read it. */
static int gl_read_rgba(d3d_surface *s, const uint32_t *r, float *out)
{
    if (cdr_renderer_is_vulkan()) return cdr_vk_read_rgba(s, r, out);
    d3d_gl_settle_errors();
    if (!post_busy) { post_twin_touch(s, 0); post_touch(post_name(s), 0); }
    if (s->container && s->level < TEX_RT(s->container)->rt_mip_skip) {
        d3d_texture *t = s->container;
        uint32_t mem = t->sysmem ? t->sysmem[s->face * t->levels + s->level] : 0;
        if (!mem) return 0;
        uint32_t w = r[2] - r[0], h = r[3] - r[1];
        float *all = malloc((size_t)s->width * s->height * 4 * sizeof *all);
        if (!all) return 0;
        d3d_format_decode(s->fmt, GPTR(mem), s->width, s->height, s->pitch, all);
        for (uint32_t y = 0; y < h; ++y)
            memcpy(out + (size_t)y * w * 4, all + ((size_t)(r[1]+y)*s->width+r[0])*4, (size_t)w*4*sizeof *all);
        free(all);
        return 1;
    }
    if (!s->fmt || s->fmt->depth || !s->fmt->internal) return 0;
    if (!read_fbo) { glGenFramebuffers(1, &read_fbo); glGenFramebuffers(1, &draw_fbo); }
    glBindFramebuffer(GL_READ_FRAMEBUFFER, read_fbo);
    attach_read(GL_COLOR_ATTACHMENT0, s);
    glReadBuffer(GL_COLOR_ATTACHMENT0);
    GLsizei w = (GLsizei)(r[2] - r[0]), h = (GLsizei)(r[3] - r[1]);
    int ok = glCheckFramebufferStatus(GL_READ_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
    if (ok) {
        while (glGetError()) {}
        if (s->fmt->is_float) {
            glReadPixels((GLint)r[0], (GLint)r[1], w, h, GL_RGBA, GL_FLOAT, out);
        } else {
            uint8_t *tmp = (uint8_t *)malloc((size_t)w * (size_t)h * 4);
            glReadPixels((GLint)r[0], (GLint)r[1], w, h, GL_RGBA, GL_UNSIGNED_BYTE, tmp);
            d3d_gl_layout_to_rgba(GL_RGBA, GL_UNSIGNED_BYTE, tmp, (uint32_t)(w * h), out);
            free(tmp);
        }
        ok = glGetError() == GL_NO_ERROR;
    }
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    RDEV->fbo_dirty = 1;
    if (!ok) return 0;
    /* Standalone GPU surfaces are stored like render targets (d3d_surface_new). */
    uint32_t usage = s->container ? s->container->usage : (s->usage | D3DUSAGE_RENDERTARGET);
    GLint sw[4];
    d3d_storage_swizzle(s->fmt, usage, sw);
    d3d_swizzle_rgba(sw, out, (uint32_t)(w * h));
    return 1;
}

typedef struct { d3d_surface *s; const uint32_t *r; float *out; int ok; } read_args;
static void run_read_rgba(void *args) { read_args *a = (read_args *)args; a->ok = gl_read_rgba(a->s, a->r, a->out); }

int d3d_gl_read_rgba(d3d_surface *s, const uint32_t *r, float *out)
{
    if (d3d_rt_executing()) return gl_read_rgba(s, r, out);
    read_args a = { s, r, out, 0 };
    d3d_rt_sync(run_read_rgba, &a);
    return a.ok;
}

/* The game's thread waits while the render thread writes the guest result. */
static void gl_read_surface(d3d_surface *src, uint32_t dst_mem, uint32_t dst_pitch)
{
    uint32_t w = src->width, h = src->height, rect[4] = { 0, 0, w, h };
    if (src->container && src->level < TEX_RT(src->container)->rt_mip_skip) {
        d3d_texture *t = src->container;
        uint32_t mem = t->sysmem ? t->sysmem[src->face * t->levels + src->level] : 0;
        if (mem) {
            uint32_t bytes = d3d_format_pitch(src->fmt, w);
            for (uint32_t y = 0; y < d3d_format_rows(src->fmt, h); ++y)
                memmove(GPTR(dst_mem + y * dst_pitch), GPTR(mem + y * src->pitch), bytes);
        }
        return;
    }
    float *px = (float *)malloc((size_t)w * h * 16);
    if (!d3d_gl_read_rgba(src, rect, px)) {
        void_log("[gl] surface %ux%u format %u cannot be read back", w, h, src->format);
        for (uint32_t y = 0; y < h; ++y) memset(GPTR(dst_mem + y * dst_pitch), 0, dst_pitch);
    } else {
        for (uint32_t y = 0; y < h; ++y)
            if (!d3d_format_encode(src->format, px + (size_t)y * w * 4, w, (uint8_t *)GPTR(dst_mem + y * dst_pitch))) {
                void_log("[gl] read back of format %u unsupported", src->format);
                break;
            }
    }
    free(px);
}

typedef struct { d3d_surface *src; uint32_t mem, pitch; } read_surface_args;
static void run_read_surface(void *args)
{
    const read_surface_args *a = (const read_surface_args *)args;
    gl_read_surface(a->src, a->mem, a->pitch);
}

typedef struct {
    d3d_surface *src;uint32_t mem,pitch;uint64_t *snapshot;int skipped;
} livery_read_args;
static void run_livery_cached_read(void *args)
{
    livery_read_args *a=args;
    uint64_t generation=a->src->container ? a->src->container->livery_write_generation : a->src->livery_write_generation;
    a->skipped=generation && *a->snapshot==generation;
    if(!a->skipped)gl_read_surface(a->src,a->mem,a->pitch);
    *a->snapshot=generation;
}
int d3d_gl_read_surface_cached(d3d_surface *src,uint32_t mem,uint32_t pitch,uint64_t *snapshot)
{
    /* Compare and read in the same render command. A producer-side comparison
     * after finish is insufficient: another guest can queue writes during the
     * machine loan, after finish's captured queue position. */
    if(g_d3d_device)d3d_rt_sync_state(g_d3d_device);
    livery_read_args a={src,mem,pitch,snapshot,0};
    d3d_rt_sync(run_livery_cached_read,&a);
    if(!a.skipped) {
        extern void ss_livery_surface(uint32_t,uint32_t,uint32_t,uint32_t,uint32_t,uint32_t,uint32_t);
        ss_livery_surface(src->com.guest,mem,src->width,src->height,src->format,src->pool,src->level);
    }
    return a.skipped;
}

void d3d_gl_read_surface(d3d_surface *src, uint32_t dst_mem, uint32_t dst_pitch)
{
    extern void ss_livery_surface(uint32_t,uint32_t,uint32_t,uint32_t,uint32_t,uint32_t,uint32_t);
    ss_livery_surface(src->com.guest,dst_mem,src->width,src->height,src->format,src->pool,src->level);
    if (d3d_rt_executing()) { gl_read_surface(src, dst_mem, dst_pitch); return; }
    if (g_d3d_device) d3d_rt_sync_state(g_d3d_device);
    read_surface_args a = { src, dst_mem, dst_pitch };
    d3d_rt_sync(run_read_surface, &a);
}

static void gl_fill(d3d_surface *dst, const uint32_t *r, uint32_t color)
{
    if (cdr_renderer_is_vulkan()) {
        d3d_device *d = RDEV;
        d3d_surface *target = d ? ui_surface(d, dst) : dst;
        uint32_t scaled[4];
        if (target && target != dst && r && d && dst) {
            for (int i = 0; i < 4; ++i)
                scaled[i] = (uint32_t)lround((double)(int32_t)r[i] *
                    (i & 1 ? (double)target->height / dst->height : (double)target->width / dst->width));
            cdr_vk_fill(target, scaled, color);
        } else cdr_vk_fill(dst, r, color);
        return;
    }
    raster_state_valid = 0;
    uint32_t scaled[4];
    d3d_surface *target = ui_surface(RDEV, dst);
    if (target != dst) {
        for (int i = 0; i < 4; ++i) scaled[i] = (uint32_t)lround((double)(int32_t)r[i] *
            (i & 1 ? (double)target->height / dst->height : (double)target->width / dst->width));
        r = scaled; dst = target;
    }
    if (!read_fbo) { glGenFramebuffers(1, &read_fbo); glGenFramebuffers(1, &draw_fbo); }
    glBindFramebuffer(GL_FRAMEBUFFER, draw_fbo);
    attach(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, dst);
    glEnable(GL_SCISSOR_TEST);
    glScissor((GLint)r[0], (GLint)r[1], (GLsizei)(r[2] - r[0]), (GLsizei)(r[3] - r[1]));
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glClearColor(((color >> 16) & 255) / 255.0f, ((color >> 8) & 255) / 255.0f, (color & 255) / 255.0f, (color >> 24) / 255.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    surface_written(dst);
    glDisable(GL_SCISSOR_TEST);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    RDEV->fbo_dirty = 1;
}

typedef struct { d3d_surface *dst; uint32_t r[4], color; } fill_args;
static void run_fill(void *args) { const fill_args *a = (const fill_args *)args; gl_fill(a->dst, a->r, a->color); }

void d3d_gl_fill(d3d_surface *dst, const uint32_t *r, uint32_t color)
{
    d3d_lockshadow_invalidate(dst ? dst->container : NULL);
    fill_args a = { dst, { r[0], r[1], r[2], r[3] }, color };
    d3d_rt_call(run_fill, &a, sizeof a);
}

/* --------------------------------------------------------------- present */
void d3d_gl_dump_frame(d3d_device *dev, const char *path)
{
    d3d_surface *bb = dev->backbuffer ? ui_surface(dev, dev->backbuffer) : NULL;
    if (!bb) return;
    uint32_t w = bb->width, h = bb->height;
    uint8_t *px = (uint8_t *)malloc((size_t)w * h * 4);
    if (!px) return;
    if (!read_fbo) { glGenFramebuffers(1, &read_fbo); glGenFramebuffers(1, &draw_fbo); }
    glBindFramebuffer(GL_READ_FRAMEBUFFER, read_fbo);
    attach_read(GL_COLOR_ATTACHMENT0, bb);
    GLenum read_status = glCheckFramebufferStatus(GL_READ_FRAMEBUFFER);
    glReadPixels(0, 0, (GLsizei)w, (GLsizei)h, GL_RGBA, GL_UNSIGNED_BYTE, px);
    GLenum read_error = glGetError();
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    dev->fbo_dirty = 1;
    if (read_status != GL_FRAMEBUFFER_COMPLETE || read_error)
        void_log("[gl] frame %u backbuffer read status %04X error %04X", dev->frame, read_status, read_error);
    {
        uint32_t step = w > 64 ? 16u : 1u, samples = 0, nonzero = 0, alpha = 0;
        for (uint32_t y = 0; y < h; y += step)
            for (uint32_t x = 0; x < w; x += step) {
                const uint8_t *p = px + ((size_t)y * w + x) * 4;
                ++samples;
                if (p[0] | p[1] | p[2]) ++nonzero;
                if (p[3] > 8) ++alpha;
            }
        void_log("[gl] frame %u backbuffer sample %u/%u nonzero-rgb, %u alpha>8", dev->frame, nonzero, samples, alpha);
    }
    FILE *f = fopen(path, "wb");
    if (f) {
        uint32_t row = w * 3, pad = (4 - row % 4) % 4, size = 54 + (row + pad) * h;
        uint8_t header[54] = { 'B', 'M' };
        memcpy(header + 2, &size, 4);
        uint32_t v = 54; memcpy(header + 10, &v, 4);
        v = 40; memcpy(header + 14, &v, 4);
        memcpy(header + 18, &w, 4); memcpy(header + 22, &h, 4);
        header[26] = 1; header[28] = 24;
        fwrite(header, 1, 54, f);
        uint8_t zero[4] = {0};
        /* BMP rows run bottom-up; the backbuffer's row 0 is the top. */
        for (uint32_t y = h; y-- > 0;) {
            for (uint32_t x = 0; x < w; ++x) {
                uint8_t *p = px + ((size_t)y * w + x) * 4;
                uint8_t bgr[3] = { p[2], p[1], p[0] };
                fwrite(bgr, 1, 3, f);
            }
            fwrite(zero, 1, pad, f);
        }
        fclose(f);
        void_log("[gl] frame %u written to %s", dev->frame, path);
    }
    free(px);
}

/* Diagnostic-only, <=512px clean target captures. Read original stored color
 * via the existing logical RGBA path; no game state/shader overrides. */
static void drawid_capture(d3d_device *d, d3d_surface *s, const char *label, unsigned seq)
{
    if (!s || !s->width || !s->height || !s->fmt || s->fmt->depth) return;
    uint32_t rect[4] = {0, 0, s->width, s->height};
    float *rgba = malloc((size_t)s->width * s->height * 16);
    if (!rgba) return;
    if (!d3d_gl_read_rgba(s, rect, rgba)) { free(rgba); return; }
    uint32_t maxdim = s->width > s->height ? s->width : s->height;
    uint32_t w = maxdim > 512 ? s->width * 512 / maxdim : s->width;
    uint32_t h = maxdim > 512 ? s->height * 512 / maxdim : s->height;
    if (!w) w = 1; if (!h) h = 1;
    uint32_t row = (w * 3 + 3) & ~3u, size = 54 + row * h;
    if (drawid_image_bytes+size > 128u*1024u*1024u) {free(rgba);return;}
    uint8_t *bmp = calloc(1, size);
    if (bmp) {
        bmp[0] = 'B'; bmp[1] = 'M'; memcpy(bmp+2,&size,4);
        uint32_t v=54; memcpy(bmp+10,&v,4); v=40; memcpy(bmp+14,&v,4);
        memcpy(bmp+18,&w,4); memcpy(bmp+22,&h,4); bmp[26]=1; bmp[28]=24;
        for (uint32_t y=0;y<h;++y) for (uint32_t x=0;x<w;++x) {
            float *c=rgba+4*((size_t)(y*s->height/h)*s->width+x*s->width/w);
            uint8_t *out=bmp+54+(h-1-y)*row+3*x;
            for (int k=0;k<3;++k) { float c0=c[2-k]; out[k]=c0<=0?0:c0>=1?255:(uint8_t)(c0*255+0.5f); }
        }
        char path[1100]; snprintf(path,sizeof path,"%s/drawid",void_data_dir()); mkdir(path,0775);
        snprintf(path,sizeof path,"%s/drawid/%s_%05u_%04u.bmp",void_data_dir(),label,d->frame,seq);
        FILE *f=fopen(path,"wb"); if(f) {drawid_image_bytes+=fwrite(bmp,1,size,f);fclose(f);} free(bmp);
    }
    free(rgba);
}
static void drawid_present(d3d_device *d)
{
    if (!drawid_enabled) return;
    if (drawid_selected(d->frame)) {
        fprintf(drawid_file,"[drawid] PRESENT f=%u time_ns=%llu\n",d->frame,(unsigned long long)void_perf_now_ns());
        drawid_capture(d,ui_surface(d,d->backbuffer),"frame",0);
        fflush(drawid_file);
    }
    char path[1100]; snprintf(path,sizeof path,"%s/draw-id-now",void_data_dir());
    FILE *f=fopen(path,"rb"); if (!f) return;
    unsigned count=0,stride=0,first=1,last=0;
    int n=fscanf(f,"%u %u %u %u",&count,&stride,&first,&last); fclose(f); unlink(path);
    if (n<2 || !count || count>300 || !stride || stride>300 || (n==4 && (first>last || last>4095))) {
        void_log("[drawid] rejected live request"); return;
    }
    drawid_live_start=d->frame+1; drawid_live_count=count; drawid_live_stride=stride;
    drawid_progress_first=first; drawid_progress_last=last;
    void_log("[drawid] live start=%u count=%u stride=%u progressive=%u..%u",drawid_live_start,count,stride,first,last);
}

static volatile int dump_requested;

/* Dump the next presented frame (scripted "shot"). */
void d3d_request_frame_dump(void) { dump_requested = 1; }

/* The EGL context/window belongs to the activity; device-owned GL state does not. */
static void gl_device_destroy(void)
{
    if (cdr_renderer_is_vulkan()) {
        scene_destroy();
        cdr_vk_shutdown();
        d3d_shader_reset();
        d3d_ff_reset();
        return;
    }
    scene_destroy();
    effect_neutral_destroy();
    d3d_surface_free_gpu(depth_feedback);
    depth_feedback = NULL;
    depth_feedback_source = 0;
    depth_feedback_valid = 0;
    depth_moved = 0;
    for (unsigned i = 0; i < 4; ++i) {
        d3d_surface_free_gpu(color_feedback[i]);
        color_feedback[i] = NULL;
    }
    for (unsigned bucket = 0; bucket < 256; ++bucket) while (srgb_views[bucket]) {
        srgb_view_entry *v = srgb_views[bucket];
        srgb_views[bucket] = v->next;
        glDeleteTextures(1, &v->view);
        free(v);
    }
    fb_srgb = -1;
    memset(srgb_bindings, 0, sizeof srgb_bindings);
    fsr1_destroy();
    multisample_destroy();
    raster_state_valid = 0;
    glUseProgram(0);
    d3d_shader_reset();
    d3d_ff_reset();
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    if (fbo) glDeleteFramebuffers(1, &fbo);
    for (int i = 0; i < FB_RING; ++i) if (fb_ring[i].name && fb_ring[i].name != fbo) glDeleteFramebuffers(1, &fb_ring[i].name);
    memset(fb_ring, 0, sizeof fb_ring);
    fb_ring_at = 0;
    for (int i = 0; i < FB_KEEP; ++i) if (fb_keep[i].name && fb_keep[i].name != fbo) glDeleteFramebuffers(1, &fb_keep[i].name);
    memset(fb_keep, 0, sizeof fb_keep);
    fb_keep_at = 0;
    if (read_fbo) glDeleteFramebuffers(1, &read_fbo);
    if (draw_fbo) glDeleteFramebuffers(1, &draw_fbo);
    fbo = read_fbo = draw_fbo = 0;
    for (int i = 0; i < 4; ++i) fb_color[i] = (fb_attachment){FB_UNKNOWN, 0, 0, 0};
    fb_depth = (fb_attachment){FB_UNKNOWN, 0, 0, 0};
    fb_depth_point = FB_UNKNOWN;
    fb_depth_w = fb_depth_h = 0;
    fb_depth_dropped = -1;
    memset(fb_bufs, 0, sizeof fb_bufs);
    fb_buf_count = -1;
    for (GLuint i = 0; i < 32; ++i) {
        glActiveTexture(GL_TEXTURE0 + i);
        glBindTexture(GL_TEXTURE_2D, 0);
        glBindTexture(GL_TEXTURE_3D, 0);
        glBindTexture(GL_TEXTURE_CUBE_MAP, 0);
        glBindSampler(i, 0);
    }
    for (int i = 0; i < sampler_count; ++i) glDeleteSamplers(1, &sampler_cache[i].sampler);
    memset(sampler_cache, 0, sizeof sampler_cache);
    sampler_count = 0;
    memset(unit_tex, 0, sizeof unit_tex);
    memset(unit_storage, 0, sizeof unit_storage);
    memset(unit_sampler, 0, sizeof unit_sampler);
    memset(unit_target, 0, sizeof unit_target);
    active_unit = -1;
    lean_drop_layouts();
    if (vao) glDeleteVertexArrays(1, &vao);
    vao = 0;
    if (up_vbo) { d3d_gpumem_stream(up_vbo,0,0); glDeleteBuffers(1, &up_vbo); }
    if (up_ibo) { d3d_gpumem_stream(up_ibo,0,0); glDeleteBuffers(1, &up_ibo); }
    for (unsigned stream = 0; stream < 16; ++stream)
        if (stream_vbos[stream]) { d3d_gpumem_stream(stream_vbos[stream],0,0); glDeleteBuffers(1, &stream_vbos[stream]); }
    memset(stream_vbos, 0, sizeof stream_vbos);
    chain_release();
    post_release();
    ring_release();
    free(sparse_indices); free(sparse_hash); free(sparse_data); free(sparse_map);
    sparse_indices = sparse_vertices = NULL; sparse_hash = NULL; sparse_data = NULL;
    sparse_capacity = sparse_hash_capacity = sparse_data_capacity = 0;
    sparse_map = NULL; sparse_map_capacity = sparse_map_generation = 0;
    vao = up_vbo = up_ibo = 0;
    memset(attr_cache, 0, sizeof attr_cache);
    attr_cache_ready = 0;
    enabled_attribs = 0;
    elem_buffer = FB_UNKNOWN;
    memset(sampler_index, 0, sizeof sampler_index);
    lean_forget();
    trace_rt = NULL;
    free(trace_before);
    trace_before = NULL;
    trace_before_w = trace_before_h = trace_seq = 0;
    trace_pixel_frame = UINT32_MAX;
    dump_requested = 0;
    draw_calls = swap_ns = 0;
    vb_upload_calls = vb_upload_bytes = vb_upload_frame_bytes = vb_upload_peak_bytes = vb_sparse_calls = vb_sparse_saved = 0;
    depth_trace_remaining = 0;
    __atomic_store_n(&depth_trace_requested, 0u, __ATOMIC_RELAXED);
    gl_census_reset();
}

static void run_device_destroy(void *unused) { (void)unused; gl_device_destroy(); }

void d3d_gl_device_destroy(void)
{
    atomic_store(&pace_restart, 1);
    d3d_rt_sync(run_device_destroy, NULL);
}

void d3d_gl_set_frame_rate(float fps)
{
    fps = gl_fps_allowed(fps);
    atomic_store(&frame_limit, fps);
    atomic_store(&pace_restart, 1);
}

float d3d_gl_frame_rate(void)
{
    return effective_frame_limit();
}

/* Present commits its GL/frame state first; audio and other guest threads may
 * run during the deadline wait without changing the simulation clock. */
void d3d_gl_frame_pace(void)
{
    float fps = effective_frame_limit();
    if (atomic_exchange(&pace_restart, 0)) frame_deadline_ns = 0;
    if (!window_mode || !atomic_load(&surface_live) || fps <= 0.0f) {
        frame_deadline_ns = 0;
        return;
    }
    uint64_t period = (uint64_t)(1e9 * limiter_period_seconds(fps, display_refresh()));
    uint64_t now = void_perf_now_ns();
    if (period != frame_period_ns || !frame_deadline_ns || now >= frame_deadline_ns + period) {
        frame_deadline_ns = now;
        frame_period_ns = period;
    }
    uint64_t slack = pace_slack_ns(fps, display_refresh());
    uint64_t wake = frame_deadline_ns > slack ? frame_deadline_ns - slack : 0;
    if (now < wake) {
        struct timespec deadline = { (time_t)(wake / 1000000000ull),
                                     (long)(wake % 1000000000ull) };
        /* The render thread does not own the guest machine. Releasing it there
         * fatals. The guest Present is the thread that may lend the machine. */
        extern int void_machine_is_owned(void);
        int release = void_machine_is_owned();
        if (release) void_blocking_begin();
        int error;
        do { error = clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &deadline, NULL); } while (error == EINTR);
        if (release) void_blocking_end();
        if (error) {
            void_log("[gl] frame deadline wait failed %d", error);
            frame_deadline_ns = 0;
            return;
        }
        now = void_perf_now_ns();
    }
    /* A slow frame or background/resume never creates a catch-up burst. */
    frame_deadline_ns = now >= frame_deadline_ns + period ? now + period : frame_deadline_ns + period;
}

static uint64_t present_game_cpu_ns, present_game_wait_ns, present_game_work_ns;
static uint64_t pending_game_work_ns;
void d3d_gl_gate_main_work(uint64_t ns) { pending_game_work_ns = ns; }
static d3d_rt_stats_t present_game_stats;

static void profile_cpu_frame(uint32_t frame)
{
    if (!gpu_begin_query && !fps_gate()) return;
    static uint64_t previous_game, previous_wait, previous_render;
    struct timespec cpu;
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &cpu);
    uint64_t render = (uint64_t)cpu.tv_sec * 1000000000ull + (uint64_t)cpu.tv_nsec;
    if (previous_game && present_game_cpu_ns >= previous_game && present_game_wait_ns >= previous_wait && render >= previous_render) {
        if (fps_gate()) gate_cpu_frame(present_game_work_ns, present_game_cpu_ns - previous_game, d3d_rt_threaded() ? render - previous_render : 0);
        else void_log("[frame] %u %llu %llu %llu %llu", frame, (unsigned long long)void_perf_now_ns(),
            (unsigned long long)(present_game_cpu_ns - previous_game),
            (unsigned long long)(present_game_wait_ns - previous_wait), (unsigned long long)(render - previous_render));
    }
    previous_game = present_game_cpu_ns; previous_wait = present_game_wait_ns; previous_render = render;
}

/* The backbuffer texture must not stay attached while present samples it.
 * A tiler stores the color when the attachment goes away; a later read of the
 * same texture through another framebuffer otherwise still sees the clear. */
static void release_draw_color(d3d_device *dev, d3d_surface *surface)
{
    if (!fbo || !surface || (surface->multisample && !surface->msrtt)) return;
    GLenum target;
    GLint level, layer;
    GLuint tex = d3d_surface_gl_texture(surface, &target, &level, &layer);
    if (!tex || target == GL_RENDERBUFFER) return;
    int attached = 0;
    for (int i = 0; i < 4; ++i) if (fb_color[i].tex == tex) attached = 1;
    if (!attached) return;
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    for (int i = 0; i < 4; ++i) if (fb_color[i].tex == tex) {
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0 + (GLenum)i, GL_TEXTURE_2D, 0, 0);
        fb_color[i] = (fb_attachment){0};
    }
    fb_buf_count = -1;
    dev->fbo_dirty = 1;
}

static GLuint window_program, window_vao, window_sampler[2];
static GLint window_image_loc = -1, window_origin_loc = -1, window_target_loc = -1, window_opaque_loc = -1;

static int window_shader_present(d3d_surface *bb, GLuint picture, int dx, int dy, int dw, int dh)
{
    static int failed;
    if (failed || !bb || bb->multisample || !bb->gl) return 0;
    if (!window_program) {
        /* Sample, do not blit. A blit copies stored alpha. X8R8G8B8 keeps that
         * channel unused (swizzle GL_ONE) and the window config has alpha, so a
         * stored 0 composites the frame away over the black window. The Y flip
         * matches the old blit: texture bottom lands on the window top. */
        const char *vs = "#version 300 es\n"
            "void main(){vec2 p=vec2(float(gl_VertexID&1),float(gl_VertexID>>1));"
            "gl_Position=vec4(p*2.0-1.0,0.0,1.0);}";
        const char *fs = "#version 300 es\nprecision highp float;\n"
            "uniform sampler2D image;uniform vec2 origin;uniform vec2 target;uniform int opaque;\n"
            "layout(location=0) out vec4 color;\n"
            "void main(){vec2 uv=(gl_FragCoord.xy-origin)/target;"
            "vec4 p=texture(image,vec2(uv.x,1.0-uv.y));"
            "color=vec4(p.rgb,opaque!=0?1.0:p.a);}";
        GLuint vsh = glCreateShader(GL_VERTEX_SHADER), fsh = glCreateShader(GL_FRAGMENT_SHADER);
        glShaderSource(vsh, 1, &vs, NULL);
        glShaderSource(fsh, 1, &fs, NULL);
        glCompileShader(vsh);
        glCompileShader(fsh);
        GLint vok = 0, fok = 0;
        glGetShaderiv(vsh, GL_COMPILE_STATUS, &vok);
        glGetShaderiv(fsh, GL_COMPILE_STATUS, &fok);
        window_program = glCreateProgram();
        glAttachShader(window_program, vsh);
        glAttachShader(window_program, fsh);
        glLinkProgram(window_program);
        glDeleteShader(vsh);
        glDeleteShader(fsh);
        GLint ok = 0;
        glGetProgramiv(window_program, GL_LINK_STATUS, &ok);
        if (!vok || !fok || !ok) {
            char log[512];
            glGetProgramInfoLog(window_program, sizeof log, NULL, log);
            void_log("[gl] window presenter shader failed: %s", log);
            glDeleteProgram(window_program);
            window_program = 0;
            failed = 1;
            return 0;
        }
        window_image_loc = glGetUniformLocation(window_program, "image");
        window_origin_loc = glGetUniformLocation(window_program, "origin");
        window_target_loc = glGetUniformLocation(window_program, "target");
        window_opaque_loc = glGetUniformLocation(window_program, "opaque");
        glGenVertexArrays(1, &window_vao);
        glGenSamplers(2, window_sampler);
        for (int i = 0; i < 2; ++i) {
            glSamplerParameteri(window_sampler[i], GL_TEXTURE_MIN_FILTER, i ? GL_LINEAR : GL_NEAREST);
            glSamplerParameteri(window_sampler[i], GL_TEXTURE_MAG_FILTER, i ? GL_LINEAR : GL_NEAREST);
            glSamplerParameteri(window_sampler[i], GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glSamplerParameteri(window_sampler[i], GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        }
        void_log("[gl] window presenter: shader");
    }
    int linear = (uint32_t)dw != bb->width || (uint32_t)dh != bb->height;
    int opaque = bb->fmt && bb->fmt->swizzle[3] == GL_ONE;
    activate_unit(upload_unit);
    glBindTexture(GL_TEXTURE_2D, picture);
    unit_tex[upload_unit] = picture;
    unit_storage[upload_unit] = picture;
    unit_target[upload_unit] = GL_TEXTURE_2D;
    glBindSampler(upload_unit, window_sampler[linear]);
    unit_sampler[upload_unit] = window_sampler[linear];
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
    if (srgb_write_control) glDisable(GL_FRAMEBUFFER_SRGB_EXT);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_STENCIL_TEST);
    glDisable(GL_CULL_FACE);
    glDisable(GL_BLEND);
    glDisable(GL_POLYGON_OFFSET_FILL);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glViewport(dx, dy, dw, dh);
    glUseProgram(window_program);
    glUniform1i(window_image_loc, (GLint)upload_unit);
    glUniform2f(window_origin_loc, (float)dx, (float)dy);
    glUniform2f(window_target_loc, (float)dw, (float)dh);
    glUniform1i(window_opaque_loc, opaque);
    glBindVertexArray(window_vao);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    glBindVertexArray(vao);
    glUseProgram(0);
    extern void d3d_shader_forget_current(void);
    d3d_shader_forget_current();
    glBindSampler(upload_unit, 0);
    unit_sampler[upload_unit] = 0;
    return 1;
}

/* The views above the game (touch controls), drawn into the window together with the frame. As a second full-screen
 * layer they cost the system's composition 5.6 ms of GPU time per frame on a tablet that always composes on the GPU.
 * The UI thread hands over a premultiplied RGBA picture (GameRoot.java); only tiles that changed are uploaded and only
 * tiles that contain something are drawn. */
#define OVERLAY_TILE 64u
#define OVERLAY_BATCH 64
static uint64_t overlay_clock(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000u + (uint64_t)t.tv_nsec / 1000000u;
}
static pthread_mutex_t overlay_lock = PTHREAD_MUTEX_INITIALIZER;
static struct {
    uint32_t *pixels, width, height, columns, rows;
    unsigned char *used, *dirty;
    int visible, any_dirty, resized;
    uint32_t image, presented;   /* counters of the handed over and of the shown picture */
    uint32_t fade_ms;            /* how long the picture takes to come in */
    uint64_t fade_from;          /* time of the first frame that shows it, 0 = not shown yet */
} overlay;
static GLuint overlay_texture, overlay_program;
static GLint overlay_image_loc, overlay_rects_loc, overlay_strength_loc;

static int overlay_enabled(void)
{
    static int state = -1;
    if (state < 0) { const char *s = getenv("SS_GLES_CONTROLS"); state = !(s && !strcmp(s, "0")); }
    return state && window_mode && !cdr_renderer_is_vulkan();
}

/* UI thread. pixels = NULL: no picture. Returns 0 if this renderer does not draw it. */
int d3d_gl_overlay_image(const void *pixels, uint32_t width, uint32_t height, uint32_t stride, uint32_t fade_ms)
{
    if (!overlay_enabled()) return 0;
    pthread_mutex_lock(&overlay_lock);
    if (!pixels) {
        overlay.visible = 0;
        free(overlay.pixels); free(overlay.used); free(overlay.dirty);
        overlay.pixels = NULL; overlay.used = overlay.dirty = NULL;
        overlay.width = overlay.height = 0;
        pthread_mutex_unlock(&overlay_lock);
        return 1;
    }
    if (width != overlay.width || height != overlay.height || !overlay.pixels) {
        free(overlay.pixels); free(overlay.used); free(overlay.dirty);
        overlay.columns = (width + OVERLAY_TILE - 1) / OVERLAY_TILE;
        overlay.rows = (height + OVERLAY_TILE - 1) / OVERLAY_TILE;
        overlay.pixels = calloc((size_t)width * height, 4);
        overlay.used = calloc(overlay.columns, overlay.rows);
        overlay.dirty = calloc(overlay.columns, overlay.rows);
        overlay.width = width; overlay.height = height;
        overlay.resized = 1;
        if (!overlay.pixels || !overlay.used || !overlay.dirty || width > 4096 || height > 4096) {
            overlay.visible = 0; overlay.width = overlay.height = 0;
            pthread_mutex_unlock(&overlay_lock);
            return 0;
        }
    }
    for (uint32_t r = 0; r < overlay.rows; ++r) {
        uint32_t y0 = r * OVERLAY_TILE, y1 = y0 + OVERLAY_TILE < height ? y0 + OVERLAY_TILE : height;
        for (uint32_t c = 0; c < overlay.columns; ++c) {
            uint32_t x0 = c * OVERLAY_TILE, n = x0 + OVERLAY_TILE < width ? OVERLAY_TILE : width - x0, y = y0;
            while (y < y1 && !memcmp((const char *)pixels + (size_t)y * stride + x0 * 4u, overlay.pixels + (size_t)y * width + x0, n * 4u)) ++y;
            if (y == y1) continue;
            uint32_t any = 0;
            for (y = y0; y < y1; ++y) {
                uint32_t *to = overlay.pixels + (size_t)y * width + x0;
                memcpy(to, (const char *)pixels + (size_t)y * stride + x0 * 4u, n * 4u);
                for (uint32_t x = 0; x < n; ++x) any |= to[x];
            }
            overlay.used[r * overlay.columns + c] = any != 0;
            overlay.dirty[r * overlay.columns + c] = 1;
            overlay.any_dirty = 1;
        }
    }
    if (!overlay.visible) { overlay.fade_ms = fade_ms; overlay.fade_from = 0; }
    overlay.visible = 1;
    ++overlay.image;
    pthread_mutex_unlock(&overlay_lock);
    return 1;
}

int d3d_gl_overlay_shown(void)
{
    pthread_mutex_lock(&overlay_lock);
    int shown = overlay.visible && overlay.presented == overlay.image;
    pthread_mutex_unlock(&overlay_lock);
    return shown;
}

static int overlay_program_ready(void)
{
    static int failed;
    if (overlay_program || failed) return overlay_program != 0;
    const char *vs = "#version 300 es\n"
        "uniform vec4 rects[64];out highp vec2 uv;\n"
        "void main(){vec4 r=rects[gl_InstanceID];uv=vec2((gl_VertexID&1)!=0?r.z:r.x,(gl_VertexID>>1)!=0?r.w:r.y);"
        "gl_Position=vec4(uv.x*2.0-1.0,1.0-uv.y*2.0,0.0,1.0);}";
    const char *fs = "#version 300 es\nprecision mediump float;\n"
        "uniform sampler2D image;uniform float strength;in highp vec2 uv;layout(location=0) out vec4 color;\n"
        "void main(){color=texture(image,uv)*strength;}";
    GLuint vsh = glCreateShader(GL_VERTEX_SHADER), fsh = glCreateShader(GL_FRAGMENT_SHADER);
    glShaderSource(vsh, 1, &vs, NULL);
    glShaderSource(fsh, 1, &fs, NULL);
    glCompileShader(vsh);
    glCompileShader(fsh);
    overlay_program = glCreateProgram();
    glAttachShader(overlay_program, vsh);
    glAttachShader(overlay_program, fsh);
    glLinkProgram(overlay_program);
    glDeleteShader(vsh);
    glDeleteShader(fsh);
    GLint ok = 0;
    glGetProgramiv(overlay_program, GL_LINK_STATUS, &ok);
    if (!ok) {
        char log[512] = "";
        glGetProgramInfoLog(overlay_program, sizeof log, NULL, log);
        void_log("[gl] touch control shader failed: %s", log);
        glDeleteProgram(overlay_program);
        overlay_program = 0;
        failed = 1;
        return 0;
    }
    overlay_image_loc = glGetUniformLocation(overlay_program, "image");
    overlay_rects_loc = glGetUniformLocation(overlay_program, "rects");
    overlay_strength_loc = glGetUniformLocation(overlay_program, "strength");
    void_log("[gl] touch controls: drawn with the frame");
    return 1;
}

/* Render thread, the window framebuffer is bound and holds the finished frame. */
static void overlay_draw(int window_width, int window_height)
{
    static GLfloat rects[1024][4];
    static unsigned count;
    static int linear;
    static uint32_t fade_ms;
    static uint64_t fade_from;
    if (!overlay_enabled() || !window_vao) return;
    if (pthread_mutex_trylock(&overlay_lock)) {
        if (!count) return;   /* the UI thread writes a new picture: show the previous one again */
    } else {
        if (!overlay.visible || !overlay_program_ready()) { count = 0; pthread_mutex_unlock(&overlay_lock); return; }
        activate_unit(upload_unit);
        if (!overlay_texture) { glGenTextures(1, &overlay_texture); overlay.resized = 1; }
        glBindTexture(GL_TEXTURE_2D, overlay_texture);
        unit_tex[upload_unit] = unit_storage[upload_unit] = overlay_texture;
        unit_target[upload_unit] = GL_TEXTURE_2D;
        if (overlay.resized) {
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, (GLsizei)overlay.width, (GLsizei)overlay.height, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
            memset(overlay.dirty, 1, (size_t)overlay.columns * overlay.rows);
            overlay.any_dirty = 1;
            overlay.resized = 0;
        }
        if (overlay.any_dirty) {
            glPixelStorei(GL_UNPACK_ROW_LENGTH, (GLint)overlay.width);
            for (uint32_t r = 0; r < overlay.rows; ++r) for (uint32_t c = 0; c < overlay.columns; ++c) {
                if (!overlay.dirty[r * overlay.columns + c]) continue;
                uint32_t x = c * OVERLAY_TILE, y = r * OVERLAY_TILE;
                glTexSubImage2D(GL_TEXTURE_2D, 0, (GLint)x, (GLint)y,
                    (GLsizei)(x + OVERLAY_TILE < overlay.width ? OVERLAY_TILE : overlay.width - x),
                    (GLsizei)(y + OVERLAY_TILE < overlay.height ? OVERLAY_TILE : overlay.height - y),
                    GL_RGBA, GL_UNSIGNED_BYTE, overlay.pixels + (size_t)y * overlay.width + x);
            }
            glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
            memset(overlay.dirty, 0, (size_t)overlay.columns * overlay.rows);
            overlay.any_dirty = 0;
            count = 0;
            for (uint32_t r = 0; r < overlay.rows; ++r) for (uint32_t c = 0; c < overlay.columns; ++c) {
                if (!overlay.used[r * overlay.columns + c]) continue;
                uint32_t end = c;
                while (end < overlay.columns && overlay.used[r * overlay.columns + end]) ++end;
                if (count < 1024) {
                    GLfloat *q = rects[count++];
                    q[0] = (GLfloat)(c * OVERLAY_TILE) / (GLfloat)overlay.width;
                    q[1] = (GLfloat)(r * OVERLAY_TILE) / (GLfloat)overlay.height;
                    q[2] = fminf((GLfloat)(end * OVERLAY_TILE) / (GLfloat)overlay.width, 1);
                    q[3] = fminf((GLfloat)((r + 1) * OVERLAY_TILE) / (GLfloat)overlay.height, 1);
                }
                c = end;
            }
        }
        linear = overlay.width != (uint32_t)window_width || overlay.height != (uint32_t)window_height;
        overlay.presented = overlay.image;
        if (!overlay.fade_from) overlay.fade_from = overlay_clock();
        fade_ms = overlay.fade_ms;
        fade_from = overlay.fade_from;
        pthread_mutex_unlock(&overlay_lock);
    }
    if (!count) return;
    activate_unit(upload_unit);
    glBindTexture(GL_TEXTURE_2D, overlay_texture);
    unit_tex[upload_unit] = unit_storage[upload_unit] = overlay_texture;
    unit_target[upload_unit] = GL_TEXTURE_2D;
    glBindSampler(upload_unit, window_sampler[linear]);
    glViewport(0, 0, window_width, window_height);
    glEnable(GL_BLEND);
    glBlendEquation(GL_FUNC_ADD);
    glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    glUseProgram(overlay_program);
    glUniform1i(overlay_image_loc, (GLint)upload_unit);
    uint64_t shown_ms = overlay_clock() - fade_from;
    glUniform1f(overlay_strength_loc, shown_ms < fade_ms ? (GLfloat)shown_ms / (GLfloat)fade_ms : 1.0f);
    glBindVertexArray(window_vao);
    for (unsigned at = 0; at < count; at += OVERLAY_BATCH) {
        unsigned n = count - at < OVERLAY_BATCH ? count - at : OVERLAY_BATCH;
        glUniform4fv(overlay_rects_loc, (GLsizei)n, rects[at]);
        glDrawArraysInstanced(GL_TRIANGLE_STRIP, 0, 4, (GLsizei)n);
    }
    glBindVertexArray(vao);
    glDisable(GL_BLEND);
    glUseProgram(0);
    extern void d3d_shader_forget_current(void);
    d3d_shader_forget_current();
    glBindSampler(upload_unit, 0);
    unit_sampler[upload_unit] = 0;
}

/* Where a present may stay: 1 the swap, 2 the ring's fence, 3 the new window surface. For the report of a hang. */
int d3d_gl_stage;
static inline void present_stage(int stage) { __atomic_store_n(&d3d_gl_stage, stage, __ATOMIC_RELAXED); }

static void gl_present(d3d_device *dev)
{
    if (!cdr_renderer_is_vulkan()) card_present();
    if (!cdr_renderer_is_vulkan()) post_present(dev);
    depth_feedback_valid = 0; /* never carry a guest depth snapshot across frames */
    depth_moved = 0;
    d3d_gl_settle_errors();
    if (dump_requested) d3d_gl_make_held_blit();
    post_promotion_present();
    if (cdr_renderer_is_vulkan()) {
        cdr_vk_present(dev);
        scene_phase = scene_promoted = 0;
        publish_ui_scale(dev);
        void_perf_frame_end(dev->frame);
        return;
    }
    present_stage(2);
    ring_frame_end();
    present_stage(0);
    d3d_palette_present(dev->frame);
    GLenum error = glGetError();
    if (error) {
        static int warned;
        if (warned++ < 20) void_log("[gl] error %04X during frame %u", error, dev->frame);
    }
    depth_trace_present(dev);
    raster_state_valid = 0;
    if (vb_upload_frame_bytes > vb_upload_peak_bytes) vb_upload_peak_bytes = vb_upload_frame_bytes;
    vb_upload_frame_bytes = 0;
    static struct timespec fps_start, cpu_start;
    static uint64_t wait_start, draws_start, swap_start_ns, game_cpu_start, discards_start;
    static d3d_rt_stats_t rt_start;
    static uint32_t fps_frame;
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    /* Every 600 frames, or every 5 s when frames are slow. */
    if (dev->frame - fps_frame >= 600 || !fps_start.tv_sec || now.tv_sec - fps_start.tv_sec >= 5) {
        struct timespec cpu;
        clock_gettime(CLOCK_THREAD_CPUTIME_ID, &cpu);
        uint64_t wait = present_game_wait_ns;
        double dt = (double)(now.tv_sec - fps_start.tv_sec) + (double)(now.tv_nsec - fps_start.tv_nsec) / 1e9;
        double dcpu = (double)(cpu.tv_sec - cpu_start.tv_sec) + (double)(cpu.tv_nsec - cpu_start.tv_nsec) / 1e9;
        uint32_t frames = dev->frame - fps_frame;
        double game_cpu = d3d_rt_threaded() ? (double)(present_game_cpu_ns - game_cpu_start) / 1e9 : dcpu;
        const d3d_rt_stats_t *rt = &present_game_stats;
        if (fps_start.tv_sec && frames && d3d_rt_threaded())
            void_log("[rt] frame %u: render thread %.1f ms busy, %.1f ms cpu per frame; game waits per frame %.2f ms "
                "for frames, %.2f ms for answers (%.1f), %.2f ms for ring/buffers (%.1f); %.0f records, %.0f KiB",
                dev->frame, (double)(rt->render_busy_ns - rt_start.render_busy_ns) / 1e6 / frames, 1000.0 * dcpu / frames,
                (double)(rt->frame_wait_ns - rt_start.frame_wait_ns) / 1e6 / frames,
                (double)(rt->sync_ns - rt_start.sync_ns) / 1e6 / frames, (double)(rt->syncs - rt_start.syncs) / frames,
                (double)(rt->ring_wait_ns - rt_start.ring_wait_ns) / 1e6 / frames,
                (double)(rt->ring_waits - rt_start.ring_waits) / frames,
                (double)(rt->records - rt_start.records) / frames, (double)(rt->bytes - rt_start.bytes) / 1024.0 / frames);
        if (fps_start.tv_sec && frames)
            void_log("[gl] frame %u: %.1f fps; per frame %.1f ms wall, %.1f ms cpu, %.1f ms machine wait, %.0f draws, "
                "%.1f ms swap; compact VB %.1f KiB/frame, %.1f calls/frame, %.1f KiB peak; sparse %llu draws %.1f MiB/frame saved; "
                "depth discarded %.0f%%; last copy shown %llu made %llu",
                dev->frame, frames / dt, 1000.0 * dt / frames, 1000.0 * game_cpu / frames,
                (double)(wait - wait_start) / 1e6 / frames, (double)(draw_calls - draws_start) / frames,
                (double)(swap_ns - swap_start_ns) / 1e6 / frames,
                (double)vb_upload_bytes / 1024.0 / frames, (double)vb_upload_calls / frames,
                (double)vb_upload_peak_bytes / 1024.0,
                (unsigned long long)vb_sparse_calls, (double)vb_sparse_saved / (1024.0 * 1024.0) / frames,
                100.0 * (double)(depth_discards - discards_start) / frames, (unsigned long long)held_blits_shown, (unsigned long long)held_blits_made);
        if (fps_start.tv_sec && frames) void_thunk_stats(frames);
        if (fps_start.tv_sec && frames) {
            extern void void_mem_summary(char *out, size_t cap);
            char mem[256];
            void_mem_summary(mem, sizeof mem);
            void_log("[mem] frame %u: %s", dev->frame, mem);
            extern void void_handoff_report(char *out, size_t cap, uint32_t frames);
            char handoff[768];
            void_handoff_report(handoff, sizeof handoff, frames);
            void_log("[cpu] frame %u: %s", dev->frame, handoff);
        }
        vb_upload_calls = vb_upload_bytes = vb_upload_peak_bytes = vb_sparse_calls = vb_sparse_saved = 0;
        draws_start = draw_calls;
        discards_start = depth_discards;
        swap_start_ns = swap_ns;
        fps_start = now;
        cpu_start = cpu;
        game_cpu_start = present_game_cpu_ns;
        rt_start = present_game_stats;
        wait_start = wait;
        fps_frame = dev->frame;
    }
    if (dev->frame == trace_pixel_frame) {
        void_log("[pixel-trace] end frame=%u draws=%u changes=%u skipped=%u", dev->frame,
            trace_pixel_draws, trace_pixel_changes, trace_pixel_skipped);
        trace_pixel_frame = UINT32_MAX;
    }
    /* Invalidate depth before the color attachment is dropped. While the pass
     * is still open, a tiler discards depth instead of writing it back. */
    if ((dev->pp[11] & 2u) && dev->auto_depth && fb_depth_point && fb_depth_point != FB_UNKNOWN &&
        fb_depth.tex && fb_depth.tex != FB_UNKNOWN) {
        fb_attachment automatic = attachment_of(dev->auto_depth);
        fb_attachment scene = attachment_of(scene_depth);
        if (same_attachment(automatic, fb_depth) || (scene_depth && same_attachment(scene, fb_depth))) {
            GLenum which[2] = { GL_DEPTH_ATTACHMENT, GL_STENCIL_ATTACHMENT };
            glBindFramebuffer(GL_FRAMEBUFFER, fbo);
            glInvalidateFramebuffer(GL_FRAMEBUFFER, fb_depth_point == GL_DEPTH_STENCIL_ATTACHMENT ? 2 : 1, which);
            ++depth_discards;
        }
    }
    if (dev->backbuffer) release_draw_color(dev, ui_surface(dev, dev->backbuffer));
    if (tracing(dev)) {
        if (trace_rt && trace_rt != dev->backbuffer) trace_dump(dev, trace_rt, "target done");
        trace_dump(dev, dev->backbuffer, "present");
        trace_rt = NULL;
        void_log("[trace] frame %u presented", dev->frame);
    }
    drawid_present(dev);
    if (dump_requested) {
        dump_requested = 0;
        char path[1100];
        snprintf(path, sizeof path, "%s/frames", void_data_dir());
        mkdir(path, 0775);
        snprintf(path, sizeof path, "%s/frames/shot_%05u.bmp", void_data_dir(), dev->frame);
        d3d_gl_dump_frame(dev, path);
    }
    if (dump_every && dev->frame % (uint32_t)dump_every == 0) {
        char path[1100];
        snprintf(path, sizeof path, "%s/frames", void_data_dir());
        mkdir(path, 0775);
        snprintf(path, sizeof path, "%s/frames/frame_%05u.bmp", void_data_dir(), dev->frame);
        d3d_gl_dump_frame(dev, path);
    }
    present_stage(3);
    if (window_mode) follow_window();
    present_stage(0);
    if (window_mode && egl_surface != EGL_NO_SURFACE) {
        EGLint sw = 0, sh = 0;
        eglQuerySurface(egl_display, egl_surface, EGL_WIDTH, &sw);
        eglQuerySurface(egl_display, egl_surface, EGL_HEIGHT, &sh);
        d3d_surface *bb = ui_surface(dev, dev->backbuffer);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
        glDisable(GL_SCISSOR_TEST);
        glDisable(GL_BLEND);
        glDisable(GL_DEPTH_TEST);
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        glClearColor(0, 0, 0, 1);
        glClear(GL_COLOR_BUFFER_BIT);
        /* Fit with the original aspect ratio; the shader flips rows to the window. */
        float scale = bb && bb->width && bb->height
            ? fminf((float)sw / (float)bb->width, (float)sh / (float)bb->height) : 0;
        int dw = bb ? (int)((float)bb->width * scale) : 0, dh = bb ? (int)((float)bb->height * scale) : 0;
        int dx = (sw - dw) / 2, dy = (sh - dh) / 2;
        GLuint picture = d3d_gl_blit_held ? attachment_of(held_blit.src).tex : bb ? bb->gl : 0;
        int shown = bb && dw > 0 && dh > 0 && window_shader_present(bb, picture, dx, dy, dw, dh);
        if (shown && d3d_gl_blit_held) { d3d_gl_blit_held = 0; ++held_blits_shown; }
        else d3d_gl_make_held_blit();
        if (!shown) {
            if (bb && dw > 0 && dh > 0) {
                if (!read_fbo) { glGenFramebuffers(1, &read_fbo); glGenFramebuffers(1, &draw_fbo); }
                glBindFramebuffer(GL_READ_FRAMEBUFFER, read_fbo);
                attach_read(GL_COLOR_ATTACHMENT0, bb);
                glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
                glDisable(GL_SCISSOR_TEST);
                glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
                glBlitFramebuffer(0, 0, (GLint)bb->width, (GLint)bb->height, dx, dy + dh, dx + dw, dy,
                    GL_COLOR_BUFFER_BIT, GL_LINEAR);
            }
        }
        overlay_draw(sw, sh);
        /* A changed limit, display rate, game request or surface takes effect here. */
        int swap = effective_swap_interval();
        if (swap != egl_swap_applied) {
            if (eglSwapInterval(egl_display, swap))
                void_log("[gl] EGL swap interval %d (game asked %d; frame limit %.3f, display %u Hz)", swap,
                    egl_swap_interval, effective_frame_limit(), display_refresh());
            else void_log("[gl] swap interval %d rejected: %04X", swap, eglGetError());
            egl_swap_applied = swap;
        }
        schedule_presentation(swap);
        /* Present hands off after the swap and frame state are committed. */
        struct timespec swap_start, swap_end;
        clock_gettime(CLOCK_MONOTONIC, &swap_start);
        present_stage(1);
        EGLBoolean presented = eglSwapBuffers(egl_display, egl_surface);
        present_stage(0);
        clock_gettime(CLOCK_MONOTONIC, &swap_end);
        if (presented && bb && dw > 0 && dh > 0) void_android_frame_presented();
        /* The launcher's renderer failure policy (cdr_renderer_failure.c): a lost context ends the start. */
        if (!presented && eglGetError() == EGL_CONTEXT_LOST) cdr_renderer_failed(1, "eglSwapBuffers: EGL_CONTEXT_LOST");
        swap_ns += (uint64_t)(swap_end.tv_sec - swap_start.tv_sec) * 1000000000ull + (uint64_t)swap_end.tv_nsec -
                   (uint64_t)swap_start.tv_nsec;
        glBindFramebuffer(GL_FRAMEBUFFER, fbo);
        dev->fbo_dirty = 1;
    } else {
        glFlush();
    }
    d3d_gl_make_held_blit();   /* no window took it */
    gpu_profile_end(dev->frame);
    extern void d3d_gpumem_report(void);
    d3d_gpumem_report();
    gl_census_present(dev->frame);
    profile_cpu_frame(dev->frame);
    dev->fbo_dirty = 1;
    raster_state_valid = 0;
    scene_phase = scene_promoted = 0;
    publish_ui_scale(dev);
    void_perf_frame_end(dev->frame);
    extern void d3d_progpack_pump(void);   /* d3d9_progpack.inc */
    d3d_progpack_pump();
    if (effect_disabled) effect_resume();
}

typedef struct { uint32_t frame; uint64_t game_cpu_ns, game_wait_ns; d3d_rt_stats_t stats; uint64_t game_work_ns; } present_args;

static void run_present(void *args)
{
    const present_args *a = (const present_args *)args;
    d3d_rt_mirror_frame(a->frame);
    present_game_cpu_ns = a->game_cpu_ns;
    present_game_wait_ns = a->game_wait_ns;
    present_game_work_ns = a->game_work_ns;
    present_game_stats = a->stats;
    gl_present(RDEV);
    d3d_rt_mirror_frame(a->frame + 1);
    d3d_rt_frame_done();
}

void (*const d3d_gl_present_record)(void *) = run_present;

void d3d_query_log(uint32_t frames);
void d3d_gl_present(d3d_device *dev)
{
    static uint32_t logged_frame, purge_frame;
    static int requests_checked;
    if (dev->frame - purge_frame >= 60) {
        /* Freed guest heap memory goes back to the system once enough of it is
         * free (memory.c); in a steady race this is one atomic load. */
        extern int void_heap_purge_if_due(char *report, size_t cap);
        char report[160];
        purge_frame = dev->frame;
        if (void_heap_purge_if_due(report, sizeof report)) void_log("[mem] frame %u: %s", dev->frame, report);
    }
    if (dev->frame - logged_frame >= 300) {
        d3d_query_log(dev->frame - logged_frame);
        logged_frame = dev->frame;
    }
    if (!requests_checked) {
        requests_checked = 1;
        /* One-shot requests are staged before launch; no gameplay file polling. */
        char path[1100];
        const char *profile = strrchr(void_data_dir(), '/');
        if (profile && !strncmp(profile + 1, "userdata-", 9)) {
            snprintf(path, sizeof path, "%s/trace-now", void_data_dir());
            if (!access(path, F_OK) && !unlink(path)) d3d_rt_sync(run_request_trace, NULL);
            snprintf(path, sizeof path, "%s/depth-trace-now", void_data_dir());
            if (!access(path, F_OK) && !unlink(path)) d3d_request_depth_trace();
            snprintf(path, sizeof path, "%s/trace-pixel-now", void_data_dir());
            FILE *pixel_file = fopen(path, "rb");
            if (pixel_file) {
                char request[128];
                size_t bytes = fread(request, 1, sizeof request - 1, pixel_file);
                int complete = !ferror(pixel_file) && fgetc(pixel_file) == EOF;
                fclose(pixel_file);
                request[bytes] = 0;
                uint32_t point[4];
                if (!unlink(path)) {
                    if (complete && !memchr(request, 0, bytes) && trace_pixel_parse(request, point))
                        d3d_rt_sync(run_request_pixel_trace, point);
                    else void_log("[pixel-trace] rejected: expected x y drawable_width drawable_height");
                }
            }
        }
        snprintf(path, sizeof path, "%s/census-now", void_data_dir());
        if (!access(path, F_OK) && !unlink(path)) {
            extern int void_mem_census(const char *path);
            snprintf(path, sizeof path, "%s/census_%06u.txt", void_data_dir(), dev->frame);
            uint64_t start = void_perf_now_ns();
            int ok = void_mem_census(path);
            void_log("[mem] census %s: %s (%.1f ms)", ok ? "written" : "failed", path, (void_perf_now_ns() - start) / 1e6);
        }
    }
    struct timespec cpu;
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &cpu);
    present_args a = { dev->frame, (uint64_t)cpu.tv_sec * 1000000000ull + (uint64_t)cpu.tv_nsec, void_lock_wait_ns(), { 0 }, pending_game_work_ns };
    d3d_rt_stats(&a.stats);
    extern void void_machine_frame(uint32_t frame, uint64_t cpu, uint64_t render_wait);
    void_machine_frame(dev->frame, a.game_cpu_ns, a.stats.frame_wait_ns + a.stats.sync_ns + a.stats.ring_wait_ns);
    d3d_rt_sync_state(dev);
    d3d_rt_frame_queued();
    d3d_rt_call(run_present, &a, sizeof a);
    d3d_rt_flush();
    d3d_rt_frame_wait(1);
}
