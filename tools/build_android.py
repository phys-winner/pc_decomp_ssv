# copied from crashday/tools/build_android.py on 2026-12-05, adapted for split_second_pc
import argparse
import contextlib

# LF-a local-status probe macros. Production uses the x87 window, not these bodies.
FPU_LOCAL = (b"#undef _st\n#undef _fp_top\n#define _st l_st\n#define _fp_top l_fp_top\n"
             b"#undef fp_occupy\n#define fp_occupy(i) lift32_occupy(&l_fpu_tw, &l_fp_top, &g_fpu_top_bias, (i))\n"
             b"#undef lift32_status\n"
             b"#define lift32_status() ((uint16_t)((lift32_status() & ~0x3800u) | "
             b"(((g_fpu_top_bias - (unsigned)l_fp_top) & 7u) << 11)))\n"
             b"#undef fp_push\n#undef fp_pop\n#undef fp_xch\n"
             b"#define fp_push(v) fp_push_tagged_local_impl(l_st, l_st_i64, &l_fp_top, &l_fpu_tw, &g_fpu_top_bias, (v))\n"
             b"#define fp_pop() fp_pop_tagged_local_impl(l_st, l_st_i64, &l_fp_top, &l_fpu_tw, &g_fpu_top_bias)\n"
             b"#define fp_xch(i) (fp_xch_local_impl(l_st, l_st_i64, (i)), lift32_clear_c1())\n"
             b"#undef RECOMP_FP_OUT\n#undef RECOMP_FP_IN\n"
             b"#define RECOMP_FP_OUT() (memcpy(g_st, l_st, sizeof l_st), "
             b"memcpy(g_st_i64, l_st_i64, sizeof l_st_i64), g_fp_top = l_fp_top, "
             b"g_fpu_tw = l_fpu_tw)\n"
             b"#define RECOMP_FP_IN() (memcpy(l_st, g_st, sizeof l_st), "
             b"memcpy(l_st_i64, g_st_i64, sizeof l_st_i64), l_fp_top = g_fp_top, l_fpu_tw = g_fpu_tw)\n")
FPU_GLOBAL = (b"#undef _st\n#undef _fp_top\n#define _st g_st\n#define _fp_top g_fp_top\n"
              b"#undef fp_occupy\n#define fp_occupy(i) lift32_occupy(&g_fpu_tw, &g_fp_top, &g_fpu_top_bias, (i))\n"
              b"#undef lift32_status\n"
              b"#undef RECOMP_FP_DEPTH\n#undef RECOMP_FP_EMPTY_WORD\n#undef RECOMP_FP_TAG_WORD\n"
              b"#undef fp_push\n#undef fp_pop\n#undef fp_xch\n"
              b"#define fp_push(v) fp_push_impl(_st, &_fp_top, (v))\n"
              b"#define fp_pop() fp_pop_impl(_st, &_fp_top)\n"
              b"#define fp_xch(i) do { double _t = _st[0]; _st[0] = _st[i]; _st[i] = _t; "
              b"int64_t _ti = g_st_i64[0]; g_st_i64[0] = g_st_i64[i]; g_st_i64[i] = _ti; lift32_clear_c1(); } while (0)\n"
              b"#undef RECOMP_FP_OUT\n#undef RECOMP_FP_IN\n"
              b"#define RECOMP_FP_OUT() ((void)0)\n#define RECOMP_FP_IN() ((void)0)\n")
from concurrent.futures import ProcessPoolExecutor, ThreadPoolExecutor, as_completed
import functools
import hashlib
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import threading
import types
import guest_address
import menu_dispatch
from generated_roster import FunctionSources, distinct_sources, inventory, owners
from settings_accounting import SettingsPlan
from third_party import prepared
from host_build_support import BuildMemoryMonitor, write_link_stubs, check_undefined

# The rewriting that runs: the files may be edited between this import and the reading of tools/*.py in lifted_inputs().
RUNNING = b"".join(hashlib.sha256(Path(path).read_bytes()).digest() for path in (__file__, guest_address.__file__, menu_dispatch.__file__))

ROOT = Path(__file__).resolve().parents[1]
SDK = Path(os.environ.get("ANDROID_SDK_ROOT", Path.home() / "AppData/Local/Android/Sdk"))
NDK = Path(os.environ.get("ANDROID_NDK_HOME", SDK / "ndk/30.0.16248370"))
CLANG = NDK / "toolchains/llvm/prebuilt/windows-x86_64/bin/clang.exe"
SHADER_COMPILER_MODULES = frozenset(("d3dcompiler", "d3dcompiler41", "d3dx9_31"))
# Split/Second stock APK uses a native d3dx9_42 (config/modules.json "d3dx9"), same exclusion as Crashday's d3dx9_43.
STOCK_EXCLUDED_MODULES = SHADER_COMPILER_MODULES | {"d3dx9"}
MOJO_SOURCES = [
    "mojoshader.c", "mojoshader_common.c", "mojoshader_assembler.c", "mojoshader_preprocessor.c",
    "mojoshader_lexer.c", "profiles/mojoshader_profile_common.c", "profiles/mojoshader_profile_glsl.c",
    "profiles/mojoshader_profile_d3d.c", "profiles/mojoshader_profile_bytecode.c", "mojoshader_effects.c",
]
HOST_SOURCES = [
    "ss_native_lib.c", "ss_ui_touch.c", "ss_pad_labels.c", "ss_pad_prompts.c", "ss_race.c", "ss_brake.c", "ss_camera.c", "ss_scene.c", "ss_modes.c",
    "ss_native_inflate.c",
    "ss_native_cull.c", "ss_native_sort.c", "ss_native_lzss.c", "ss_native_sampler.c", "ss_native_mopp.c",
    "ss_native_solver.c", "ss_native_mesh.c", "ss_native_spline.c", "ss_native_input.c",
    "ss_havok_native.c",
    "ss_fmod_native_dsp.c", "fps_unlock.c", "ss_boa.c", "streak_rebuild.c", "power_cheat.c", "port_cheats.c",
    "main.c", "core.c", "memory.c", "guest_mem.c", "threads.c", "pe.c", "pe_resources.c",
    "files.c", "strings.c", "kernel32.c", "system.c", "system_parameters.c", "user32.c",
    "input.c", "dinput8.c", "com.c", "eh.c", "dsound.c", "waveout.c", "android_audio.c", "ss_audio_native.c", "ss_fmod_output.c", "ss_bink_audio.c", "network.c", "ss_online.c", "ss_relay.c", "ss_online_jni.c", "imm32.c",
    "setupapi.c", "argv.c", "compat.c", "crt_compat.c", "hooks.c", "ss_stubs.c", "rpc.c", "bstr.c", "perf.c", "unsupported.c",
    "d3d9_device.c", "d3d9_resource.c", "d3d9_gl.c", "d3d9_shader.c", "d3d9_thread.c", "d3d9_texel.c",
    "cdr_renderer.c", "cdr_renderer_failure.c", "cdr_vk_loader.c", "cdr_vk.c",
    "cdr_shaderlib.c", "cdr_effect.c", "cdr_gamma.c", "cdr_shader_patch.c", "d3d9_format.c", "d3d9_ff.c", "d3dx9.c", "d3dx_math.c", "misc.c",
    "rawinput.c", "xinput.c", "display.c", "winstrings.c", "gdi.c", "android_main.c", "android_assets.c",
    "adpf.c", "ss_hangwatch.c",
]


def included_files(rule, source):
    """The files a clang -MD rule names, without the source itself and the NDK's own headers (the compiler is in the digest)."""
    names = re.split(r"(?<!\\)\s+", rule.replace("\\\n", " ").split(": ", 1)[1].strip())
    names = [name.replace("\\ ", " ") for name in names]
    toolchain = CLANG.parents[1].as_posix().lower()
    return sorted({name for name in names if name.replace("\\", "/").lower() != source.as_posix().lower()
                   and not name.replace("\\", "/").lower().startswith(toolchain)})


VULKAN_SOURCES = {"cdr_vk_loader.c", "cdr_vk.c"}


def gles_shader_library(folder):
    """cdr_shader_library_gles.inc: the shader library without the SPIR-V arrays, which only the Vulkan renderer reads."""
    text = (ROOT / "android/host/cdr_shader_library.inc").read_text(encoding="utf-8")
    text, arrays = re.subn(r"^static const uint32_t spv_\d+\[\] = \{[^;]*\};\n", "", text, flags=re.M)
    text, rows = re.subn(r"(sizeof glsl_\d+,)spv_\d+,\d+,", r"\1NULL,0,", text)
    if not arrays or arrays != rows or "spv_" in text:
        raise SystemExit(f"cdr_shader_library.inc: {arrays} SPIR-V arrays, {rows} shaders; adapt gles_shader_library()")
    folder.mkdir(parents=True, exist_ok=True)
    path = folder / "cdr_shader_library_gles.inc"
    if not path.is_file() or path.read_text(encoding="utf-8") != text:
        path.write_text(text, encoding="utf-8")


# `rep movsd` / `rep movsw` / `rep movsb` lift to one guest element per loop
# iteration, through volatile guest accesses and the global register file. With
# DF=0 and no replicating overlap the copy is memmove (recomp_movs_fast in
# recomp_types.h); the original loop stays as the fallback, so the result is
# identical. Adapted from Heroes V (homm5/tools/build_android.py). A 1,244-byte
# struct copy (sub_006D2620) alone was 17% of the game thread in a race
# (Pixel 10a, 2026-11-06).
REP_MOVS = ((b"while (ecx) { MEM32(edi) = MEM32(esi); esi += _df * 4; edi += _df * 4; --ecx; }", 4),
            (b"while (ecx) { MEM16(edi) = MEM16(esi); esi += _df * 2; edi += _df * 2; --ecx; }", 2),
            (b"while (ecx) { MEM8(edi) = MEM8(esi); esi += _df * 1; edi += _df * 1; --ecx; }", 1))

LOCK_ADD_RE = re.compile(
    rb"_flag_a = \(uint32_t\)\(MEM32\((?P<a>[^;\n]+?)\)\); _flag_b = \(uint32_t\)\((?P<b>[^;\n]+?)\);(?P<nl>\r?\n)"
    rb"(?P<cf>[ \t]*_cf = [^\n]*\n)"
    rb"(?P<ind>[ \t]*)MEM32\((?P=a)\) = MEM32\((?P=a)\) \+ (?P=b); /\* (?P<va>0x[0-9A-F]+): lock add (?P<rest>[^*]*)\*/")


def atomic_lock_ops(text):
    """parallel-guest: lifted `lock add dword ptr [m], r` (binkw32 has 6) as a real atomic RMW."""
    return LOCK_ADD_RE.sub(
        lambda m: b"_flag_a = __atomic_fetch_add(&MEM32(" + m["a"] + b"), (uint32_t)(" + m["b"]
        + b"), __ATOMIC_SEQ_CST); _flag_b = (uint32_t)(" + m["b"] + b");" + m["nl"] + m["cf"] + m["ind"]
        + b"/* " + m["va"] + b": lock add " + m["rest"] + b"(atomic) */", text)


def fast_rep_movs(text):
    for loop, unit in REP_MOVS:
        if loop in text:
            text = text.replace(loop, b"{ if (_df > 0 && recomp_movs_fast(edi, esi, ecx, %du)) "
                                      b"{ esi += ecx * %du; edi += ecx * %du; ecx = 0; } else %s }" % (unit, unit, unit, loop))
    return text


# 00515B10 / 00515BD0 upload the vertex / pixel shader constants and format every vector for a debug print whose
# body is a bare `ret` in this build (00A77A30). Taking the "no vectors to print" branch skips only that loop: the
# upload that follows reads its registers again and the callers use no result.
DEAD_DEBUG_PRINTS = (
    b"if (CMP_BE(_flag_a, _flag_b)) goto L_00515B84; /* 0x00515B42: jbe 0x515b84 */",
    b"if (CMP_BE(_flag_a, _flag_b)) goto L_00515C40; /* 0x00515BFE: jbe 0x515c40 */",
)


def skip_dead_debug_prints(text):
    for branch in DEAD_DEBUG_PRINTS:
        if branch in text:
            text = text.replace(branch, branch[branch.index(b"goto "):])
    return text


# The guest takes these spin locks with InterlockedCompareExchange and frees them with a plain mov. x86 keeps the stores
# before it in order; Armv8 may show another core the free lock first and the data written under it later.
# Address of the mov: (register, value of a free lock). The bodies hold copies of each other's tails, so one mov is in many places.
RELEASE_STORES = {0x008FE249: (b"ecx", 0), 0x0053C3B5: (b"ebx", 1), 0x00540415: (b"eax", 1),
                  0x0054051D: (b"eax", 1), 0x005405F4: (b"esi", 1), 0x005406CD: (b"esi", 1)}


def release_stores(text, applied):
    """The stores that free a guest lock, with release order; the addresses that were found are added to `applied`."""
    for address, (register, value) in RELEASE_STORES.items():
        mark = b" /* 0x%08X: mov " % address
        if mark not in text:
            continue
        plain = b"MEM32(%s) = %d;" % (register, value) + mark
        if text.count(mark) != text.count(plain):
            raise ValueError(f"release_stores: unknown form of the store at {address:08X}")
        text = text.replace(plain, b"__atomic_store_n((uint32_t *)&MEM32(%s), %du, __ATOMIC_RELEASE);" % (register, value) + mark)
        applied.add(("release", address))
    return text


# Hot lifted functions with a hand-written equivalent (android/host/ss_native_cull.c, _sort.c, _lzss.c, _sampler.c, _mopp.c,
# _mesh.c, _spline.c, _input.c).
# The lifted body stays as <name>_lifted; userdata option native-kernels=0 (SS_NATIVE_KERNELS) selects it.
NATIVE_KERNELS = {
    0x00AB2D30: "ss_replay_camera",
    0x0086DC10: "ss_audio_bank_cached",
    0x0047F560: "ss_online_menu",
    0x007BBF50: "ss_fps_replay", 0x004B5080: "ss_fps_controller",
    0x007BBEC0: "ss_fps_replay_request",
    0x007BB8D0: "ss_fps_replay_consume",
    0x004B0B60: "ss_fps_start",
    0x004CD070: "ss_fps_director", 0x004B2760: "ss_fps_race",
    0x004B2210: "ss_fps_pause",
    0x004EB610: "ss_fps_helicopter_tilt",
    0x008CFC40: "ss_fps_vertical_damping",
    0x00454C60: "ss_fps_screen", 0x004D6150: "ss_fps_dpad",
    0x0079DCA0: "ss_fps_replay_pose",
    0x0057DBD0: "ss_fps_timeline", 0x00581E00: "ss_fps_timeline",
    0x00581F60: "ss_fps_timeline", 0x00582E80: "ss_fps_timeline",
    0x00582220: "ss_fps_timeline",
    0x00895060: "ss_boa_shadow_high_fit", 0x00898DD0: "ss_boa_shadow_medium_fit",
    0x008982E0: "ss_boa_shadow_high_setup", 0x008999E0: "ss_boa_shadow_medium_setup",
    0x00894CE0: "ss_boa_shadow_high_compare", 0x00898C10: "ss_boa_shadow_medium_compare",
    0x0049B590: "ss_boa_motion_blur", 0x0049A8A0: "ss_boa_grade",
    0x0082BAF0: "ss_native_cull_dispatch", 0x006EA260: "ss_native_sort_pairs",
    0x006EA080: "ss_native_sort_records", 0x0060C6B0: "ss_native_sort_words",
    0x00516C00: "ss_native_sampler_bind", 0x00515DA0: "ss_native_constants",
    0x00515890: "ss_native_vertex_constants", 0x00515950: "ss_native_pixel_constants",
    0x006EA320: "ss_native_mopp_obb", 0x006EB020: "ss_native_mopp_ray",
    0x005FBFC0: "ss_native_mesh_triangle",
    0x00501240: "ss_native_turn", 0x00A1DA20: "ss_native_track_edge", 0x00A1DAB0: "ss_native_track_edge2",
    0x00A1DE60: "ss_native_track_point", 0x00410810: "ss_native_buttons",
    # Per-frame logic kept at the stock rate above 30 FPS (android/host/fps_unlock.c); at 30 they only call the lifted body.
    0x004CD6C0: "ss_fps_rumble", 0x00543620: "ss_fps_icon_glow", 0x0048EF00: "ss_fps_lowres_ramp",
    0x00AE1140: "ss_fps_exposure", 0x0084B1A0: "ss_fps_wheel_effects", 0x0083F620: "ss_fps_scrape",
    0x004EA520: "ss_fps_helicopter", 0x004E98B0: "ss_fps_helicopter_move", 0x004E83C0: "ss_fps_track_walk",
    0x00474220: "ss_fps_turntable", 0x00857630: "ss_fps_engine_sound",
    # The roll of the camera against a tilted phone (android/host/ss_camera.c).
    0x004B8EC0: "ss_camera_views",
    # Optional solo Deadline overlay (android/host/ss_modes.c).
    0x0077A980: "ss_modes_menu", 0x0077AC40: "ss_modes_tracks",
    0x004868B0: "ss_modes_movie_id", 0x004797A0: "ss_modes_movie",
    0x004453A0: "ss_modes_start", 0x00445490: "ss_modes_tick", 0x007CBCE0: "ss_modes_hud",
    0x0078D880: "ss_modes_select", 0x00A15DF0: "ss_modes_text",
    0x008025E0: "ss_modes_results", 0x00824850: "ss_modes_drift",
    0x004EE4B0: "ss_modes_target", 0x004DD2E0: "ss_modes_label",
    0x0042A960: "ss_modes_air_reset", 0x0044BBB0: "ss_modes_air_rank",
    0x0042ABD0: "ss_modes_air_score",
    0x004EE380: "ss_modes_air_leader", 0x00442D10: "ss_modes_air_end",
    0x0055A630: "ss_modes_air_dials",
    0x00401350: "ss_modes_audio_mount",
    0x007EC640: "ss_modes_blue_impact",
}
# Loops inside a lifted function: the entry is called at the label with the registers in the CPU context, may
# advance them (the x87 stack stays as it is), and the lifted code goes on at the label from there. With exits the
# entry returns 0 to go on at the label or n for exits[n - 1]. That jump is an asm goto because a C branch would
# change the function's profile hash, and the lifted rest would lose its profile.
NATIVE_BLOCKS = {
    (0x004EFC00, 0x004F05DF): ("ss_modes_air_wave",),
    (0x008025E0, 0x008026E7): ("ss_modes_dnf",),
    (0x00805C10, 0x00805CDE): ("ss_modes_objective",),
    (0x00802FD0, 0x008033EE): ("ss_modes_icon",),
    # JustMadeActive jumps into 808560 at 808A82. The lift embeds that tail.
    (0x00808890, 0x008085E3): ("ss_modes_finish",),
    (0x005747B0, 0x0057487E): ("ss_native_lzss",),
    (0x006BF520, 0x006BF6CB): ("ss_native_solver_rows",), (0x006BF520, 0x006C512A): ("ss_native_solver_bodies",),
    (0x006E8C60, 0x006E8FF0): ("ss_native_pair_boxes", 0x006E9B80, 0x006E9046),
}


def native_kernels(text, applied):
    """Both tables put into one generated file; the keys that were found in it are added to `applied`."""
    declarations = b""
    for address, entry in NATIVE_KERNELS.items():
        name, call = b"sub_%08X" % address, entry.encode()
        head = b"void %s(void) {" % name
        if head in text:
            text = text.replace(head, b"static void %s_lifted(void);\nvoid %s(void) { %s(%s_lifted); }\nstatic void %s_lifted(void) {"
                                % (name, name, call, name, name), 1)
            declarations += b"extern void %s(void (*)(void));\n" % call
            applied.add(address)
    for (address, label), (entry, *exits) in NATIVE_BLOCKS.items():
        start, call = text.find(b"void sub_%08X(void) {" % address), entry.encode()
        if start >= 0:
            at = text.index(b"\n", text.index(b"\nL_%08X:" % label, start, text.index(b"\n}", start)) + 1) + 1
            code = b"    RECOMP_REGS_OUT(); %s(); RECOMP_REGS_IN();\n" % call
            if exits:
                jumps = b"".join(b"cmp %%w0, #%d\\n b.ne 1f\\n b %%l%d\\n 1: " % (n, n) for n in range(1, len(exits) + 1))
                code = (b"    { RECOMP_REGS_OUT(); int _exit = %s(); RECOMP_REGS_IN();\n"
                        b"      __asm__ goto(\"%s\" : : \"r\"(_exit) : \"cc\" : %s); }\n"
                        % (call, jumps, b", ".join(b"L_%08X" % x for x in exits)))
            text = text[:at] + code + text[at:]
            declarations += b"extern %s %s(void);\n" % (b"int" if exits else b"void", call)
            applied.add((address, label))
    if declarations:
        at = text.index(b"\n", text.index(b'#include "functions.h"')) + 1
        text = text[:at] + declarations + text[at:]
    return text


def check_native_applied(applied):
    """An entry whose function is not in the game module would be lost without a word: correct, but the slow lifted code."""
    lost = [f"NATIVE_KERNELS sub_{address:08X} ({entry})" for address, entry in NATIVE_KERNELS.items() if address not in applied]
    lost += [f"NATIVE_BLOCKS sub_{key[0]:08X} at L_{key[1]:08X} ({entry[0]})" for key, entry in NATIVE_BLOCKS.items() if key not in applied]
    lost += [f"RELEASE_STORES {address:08X}" for address in RELEASE_STORES if ("release", address) not in applied]
    if lost:
        raise ValueError("native code never applied, no such function in generated/splitsecond: " + ", ".join(lost))


# The lifted module whose x87 stack moves into C locals (tools/x87_locals.py): d3dx9_43's
# texture decoding and conversion, x87 code that dominated the rest of map loading.
X87_LOCAL_MODULES = ("d3dx9",)


def x87_sources(generated, lifted):
    """{source: rewritten text} for the X87_LOCAL_MODULES bodies whose x87 depth is known, and
    the plan's receipt. The plan covers every module (a body's interface depends on its
    callees') and is recomputed whenever a generated source or the tool changes."""
    import x87_locals
    inputs = hashlib.sha256((ROOT / "tools/x87_locals.py").read_bytes())
    for source in lifted:
        inputs.update(source.relative_to(ROOT).as_posix().encode())
        inputs.update(hashlib.sha256(source.read_bytes()).digest())
    inputs = inputs.hexdigest()
    stamp = x87_locals.OUT_DIR / "x87.stamp"
    if not x87_locals.X87_JSON.is_file() or not stamp.is_file() or stamp.read_text().strip() != inputs:
        x87_locals.analyse()
        stamp.write_text(inputs + "\n")
    plan = x87_locals.Plan()
    rewritten = {}
    for source in lifted:
        if source.parent.parent != generated or source.parent.name not in X87_LOCAL_MODULES:
            continue
        text = source.read_bytes()
        changed = x87_locals.apply_x87(text, plan)
        if changed != text:
            rewritten[source] = changed
    return rewritten, {"modules": list(X87_LOCAL_MODULES), "plan_sha256": sha(x87_locals.X87_JSON),
                       "inputs_sha256": inputs, "tool_sha256": sha(ROOT / "tools/x87_locals.py"),
                       "sources": len(rewritten), "bodies": dict(sorted(plan.stats.items()))}


def generated_flags(common, source, generated, separate, game_flags, fmod_o3=False, cpu_tune="cortex-a73"):
    flags = common + ["-w", "-DRECOMP_GENERATED_CODE"]
    if source != generated / "dispatch.c" and separate:
        flags += ["-DRECOMP_GUEST_PROVENANCE"]
    if source.parent == generated / "splitsecond":
        flags = [flag for flag in flags if flag not in {"-O2", "-w"}]
        flags += ["-O3", "-mtune=" + cpu_tune, "-Wno-everything", *game_flags]
    elif fmod_o3 and source.parent == generated / "fmodex":
        flags = [flag for flag in flags if flag != "-O2"] + ["-O3"]
    if source.parent == generated / "fmodex" and cpu_tune != "cortex-a73":
        flags += ["-mtune=" + cpu_tune]
    return flags


# Lean x87 (RECOMP_X87_LEAN in recomp_types.h): ST(0) is a local pointer into the x87 window and no tag word, TOP, C1
# or int64 shadow is kept. Game TUs that observe that state stay on the full model: FNSAVE/FNSTENV/FLDENV/FINIT/FXAM and
# `fild qword` (these do not even compile lean), FPREM1 through the host helper (0205 0392 0393),
# and the CRT math-error helpers that test the inexact flag or return the whole status word (0196 0205 0684 0685 0686).
X87_FULL_TUS = frozenset("functions_%s.c" % n for n in (
    "0001", "0004", "0011", "0038", "0052", "0060", "0084", "0189", "0192", "0193", "0202", "0203",
    "0208", "0230", "0315", "0331", "0335", "0337", "0383", "0390", "0646", "0648", "0650", "0655",
    "0711", "0712", "0715", "0196", "0205", "0392", "0393", "0684", "0685", "0686",
))
# Game files of that list where only a few functions need the full model, nearly always for `fild qword`: those stay,
# every other x87 function goes into a second, lean object (<name>_lean.o). The CRT and packer files stay whole: they
# save and test the state itself. No function here reads more of the status word than the compare bits (x87_reads_state).
X87_SPLIT_TUS = frozenset("functions_%s.c" % n for n in (
    "0001", "0004", "0011", "0038", "0052", "0060", "0084", "0189", "0208", "0230", "0315", "0331", "0335", "0337",
    "0383", "0390",
))
X87_USE_RE = re.compile(rb"\bfp_(?:push|pop|xch|occupy)\b|\b_st\[")
X87_STATE_RE = re.compile(rb"\b(?:lift32_env|lift32_fninit|lift32_fnclex|lift32_fist\w*|void_fpu_remainder|g_fpu_\w+|_fp_top|g_fp_top|fp_push_i64)\b"
                          rb"|: (?:fxam|fild qword|frndint|fincstp|fdecstp|ffree)\b")
# Keep an exported wrapper and its static lifted body in the same x87 object.
GAME_BODY_RE = re.compile(rb"^void sub_(?P<address>[0-9A-F]{8})\(void\) \{"
                          rb"(?:[^{}]*\}\r?\nstatic void sub_(?P=address)_[A-Za-z0-9_]+\(void\) \{)?"
                          rb".*?^\}\r?\n", re.M | re.S)


def x87_reads_state(body):
    """True if the function needs the tag word, TOP, the integer shadows or status bits other than C0, C2 and C3, or
    sets sticky status flags (FIST), which CRT code may test later."""
    if X87_STATE_RE.search(body):
        return True
    code = [m[2] for m in re.finditer(rb"/\* 0x([0-9A-F]{8}): (.*?) \*/", body)]
    code = [text for i, text in enumerate(code) if not i or text != code[i - 1]]
    for i, text in enumerate(code):
        if b"stsw" in text:
            use = next((t for t in code[i + 1:i + 5] if re.search(rb"\b(?:e?ax|ah|al|sahf)\b", t)), b"")
            mask = re.fullmatch(rb"test ah, (\w+)", use)
            if not text.endswith(b" ax") or not (use.strip() == b"sahf" or mask and not int(mask[1], 0) & ~0x45):
                return True
    return False


def x87_part(text, lean):
    """One of the two objects of a X87_SPLIT_TUS file: its lean functions, or everything else."""
    is_lean = lambda body: bool(X87_USE_RE.search(body)) and not x87_reads_state(body)
    rest = GAME_BODY_RE.sub(b"", text)   # includes, declarations and one-line helpers: both objects get them
    if any(line.strip() and not line.startswith((b"#", b"extern ", b"static ")) for line in rest.splitlines()):
        raise ValueError("unexpected text between the functions of a split x87 file")
    if not lean:
        return GAME_BODY_RE.sub(lambda m: b"" if is_lean(m[0]) else m[0], text)
    return rest + b"".join(m[0] for m in GAME_BODY_RE.finditer(text) if is_lean(m[0]))


def verify_x87_part(parent, child, lean):
    """Check actual bytes against a disjoint, exhaustive assignment of intact owner groups."""
    groups = list(GAME_BODY_RE.finditer(parent))
    addresses = [int(m['address'], 16) for m in groups]
    if addresses != owners(parent) or len(addresses) != len(set(addresses)):
        raise ValueError("Missing or duplicate x87 owner")
    shared, selected = [], []
    end = 0
    for group in groups:
        bodies = re.findall(rb'^static void sub_([0-9A-F]{8})_\w+\(void\) \{', group[0], re.M)
        if bodies and bodies != [group['address']]:
            raise ValueError("Mismatched x87 wrapper and static body")
        gap = parent[end:group.start()]
        shared.append(gap)
        if not lean:
            selected.append(gap)
        if (bool(X87_USE_RE.search(group[0])) and not x87_reads_state(group[0])) == lean:
            selected.append(group[0])
        end = group.end()
    shared.append(parent[end:])
    if re.search(rb'^static void sub_\w+\(void\) \{', b''.join(shared), re.M):
        raise ValueError("Detached static body in split x87 source")
    expected = b''.join(shared + selected) if lean else b''.join(selected) + parent[end:]
    if child != expected:
        raise ValueError("Wrong x87 partition or damaged owner group")


def sha(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def generated_sources(folder, excluded=()):
    specs = json.loads((ROOT / "config/modules.json").read_text(encoding="utf-8"))["modules"]
    included = re.findall(r'^\s*\{\s*"([^"]+)"', (folder / "modules.inc").read_text(encoding="utf-8"), re.M)
    by_file = {row["file"]: row for row in specs}
    if not included or len(set(included)) != len(included) or set(included) - by_file.keys():
        raise ValueError("Generated module list is empty, duplicated or unknown")
    sources, pinned = [folder / "dispatch.c"], {}
    if (folder / "setjmp_continuations.c").is_file():
        sources.append(folder / "setjmp_continuations.c")
        pinned[folder / "setjmp_continuations.c"] = sha(folder / "setjmp_continuations.c")
    for name in included:
        spec = by_file[name]
        if spec["name"] in excluded:
            continue
        directory = folder / spec["name"]
        report_path = directory / "report.json"
        raw_report = report_path.read_bytes()
        report = json.loads(raw_report)
        if report.get("status") != "GENERATED":
            raise ValueError(f"Static generation is incomplete: {name}")
        image = folder / "input" / spec["file"]
        if sha(image) != report.get("image_sha256") or report.get("original_sha256") != spec["sha256"]:
            raise ValueError(f"Generated input hash differs from its report: {name}")
        pinned[image] = sha(image)
        pinned[report_path] = hashlib.sha256(raw_report).hexdigest()
        continuations = directory / "setjmp_continuations.c"
        if continuations.is_file():
            sources.append(continuations)
            pinned[continuations] = sha(continuations)
        if spec["name"] == "splitsecond":
            if report.get("module") != name:
                raise ValueError(f"Wrong generated module report: {name}")
            from settings_pipeline import check_roster
            units = inventory(directory, report)
            check_roster(report, units)
            sources.extend(units)
            pinned.update({path: digest for path, (_, digest) in units.items()})
            continue
        for relative in report["sources"]:
            source = (directory / relative).resolve()
            if source.parent != directory or source.suffix != ".c" or not source.is_file():
                raise ValueError(f"Invalid generated source: {relative}")
            sources.append(source)
    distinct_sources(sources)
    pinned[folder / "modules.inc"] = sha(folder / "modules.inc")
    pinned[folder / "dispatch.c"] = sha(folder / "dispatch.c")
    from fmod_dsp_scalar import check_generated
    check_generated(source for source in sources if source.parent.name == "fmodex")
    return sources, pinned


def stock_dispatch(source, excluded):
    headers = tuple(f'#include "{m["name"]}/'.encode() for m in excluded)
    ranges = [(int(m['base'], 0), int(m['base'], 0) + int(m['size_of_image'], 0)) for m in excluded]
    def keep(line):
        if headers and line.startswith(headers):
            return False
        entry = re.match(rb'\s*\{0x([0-9A-Fa-f]+)u,', line)
        if entry:
            address = int(entry[1], 16)
            return not any(lo <= address < hi for lo, hi in ranges)
        return True
    lines = filter(keep, source.splitlines(keepends=True))
    return re.sub(rb"const uint32_t recomp_dispatch_count = \d+;",
                  b"const uint32_t recomp_dispatch_count = sizeof recomp_dispatch_table / sizeof recomp_dispatch_table[0];",
                  b"".join(lines))


def lacking_hooks(paths):
    import lift_splitsecond as lift
    hooks = [h for name, _, h in lift.HOST_HOOKS if name == paths[0].parent.name and h not in (lift.hook_ai_fps, lift.hook_pad_labels)]
    texts = ((path, path.read_text(encoding="utf-8")) for path in paths)
    return [(f"{h.__module__}.{h.__name__}", path.name) for path, text in texts for h in hooks if h(0, text) != text]


def lifted_inputs(base, lifted, args):
    """Everything that decides what a lifted text is rewritten to: all lifted texts, the tools and their tables, the arguments, and
    the game addresses that host sources name (call_facts.named). The headers and the flags of an object are compared on their own."""
    import call_facts
    call_facts.named.cache_clear()
    spans = [range(int(m["base"], 0), int(m["base"], 0) + int(m["size_of_image"], 0)) for m in call_facts.modules()]
    named = sorted(n for n in call_facts.named() if any(n in span for span in spans))
    # The PE read tracer changes only the host object list and the flags
    # of core.c and pe.c. Switching it cannot change the lifted texts.
    options = {key: str(value) for key, value in sorted(vars(args).items()) if key not in {"jobs", "rebuild", "image_audit"}}
    digest = hashlib.sha256(base + RUNNING + json.dumps([named, options]).encode())
    for path in [*sorted(lifted), *sorted((ROOT / "tools").glob("*.py")), *sorted((ROOT / "config").glob("*.json"))]:
        digest.update(path.relative_to(ROOT).as_posix().encode() + hashlib.sha256(path.read_bytes()).digest())
    return digest.digest()


def check_hooks(folder, jobs):
    """The hooks of lift_splitsecond.py go into the lifted texts at lift time only: stop when one is missing there.
    hook_ai_fps adds its lines again on every run, so this way says nothing about it."""
    paths, missing = sorted(folder.glob("functions_*.c")), {}
    with ProcessPoolExecutor(jobs) as pool:
        for found in pool.map(lacking_hooks, [part for part in (paths[i::jobs * 2] for i in range(jobs * 2)) if part]):
            for name, file in found:
                missing.setdefault(name, []).append(file)
    if missing:
        raise RuntimeError(f"generated/{folder.name} lacks hooks: " + "; ".join(f"{n}: {' '.join(sorted(f)[:15])}" for n, f in missing.items()) +
                           " -> apply these hooks to the files (read_text, write_text), then run tools/call_facts.py")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--generated", type=Path, default=ROOT / "generated")
    parser.add_argument("--output", type=Path, default=ROOT / "build/android/splitsecond-arm64")
    parser.add_argument("--parallel-guest-build", action="store_true", help="Build the opt-in parallel-guest variant (VOID_CPU_TLS + SS_PARALLEL_GUEST_BUILD); runtime switch: userdata parallel-guest=1")
    parser.add_argument("--jobs", type=int, default=4)
    parser.add_argument("--rebuild", action="store_true", help="Ignore cached compilation objects")
    parser.add_argument("--pgo-allow-stale", action="store_true",
                        help="Warn instead of failing when lifted code changed after the profile was taken "
                             "(changed functions lose PGO, the rest keep it)")
    parser.add_argument("--link-test", action="store_true", help="Link host with empty generated dispatch interfaces")
    parser.add_argument("--host-only", action="store_true",
                        help="Compile HOST_SOURCES to objects; do not link and do not require generated code")
    parser.add_argument("--native-math", action="store_true",
                        help="Apply Crashday game_optimizations/native_math to the lifted game module (off; those tools are game-specific)")
    parser.add_argument("--cpu-tune", choices=("cortex-a73", "cortex-a76", "cortex-a77", "cortex-x4"), default="cortex-a73",
                        help="Scheduling tuning only; baseline ARMv8-A ISA is unchanged")
    parser.add_argument("--march", choices=("armv8-a", "armv8.2-a"), default="armv8-a",
                        help="Target ISA (default keeps the compiler baseline)")
    fmod_opts = parser.add_mutually_exclusive_group()
    fmod_opts.add_argument("--fmod-o3", action="store_true", dest="fmod_o3", help="Compile lifted FMOD at -O3; strict FP flags remain")
    fmod_opts.add_argument("--no-fmod-o3", action="store_false", dest="fmod_o3", help="A/B lifted FMOD at -O2")
    parser.set_defaults(fmod_o3=False)
    parser.add_argument("--diagnostics", action="store_true")
    parser.add_argument("--image-audit", action="store_true",
                        help="diagnosis: log PE code-section reads (package with --full-images, check with pack_images.py --audit)")
    parser.add_argument("--vulkan", action="store_true",
                        help="compile the Vulkan renderer in; the package is OpenGL ES only (owner, 2026-12-23) and leaves out its 40 MB of shaders")
    parser.add_argument("--rt-check", action="store_true")
    parser.add_argument("--shared", action="store_true")
    parser.add_argument("--with-d3dx-reference", action="store_true",
                        help="Keep the lifted D3DX9 reference in a shared diagnostic build")
    profiles = parser.add_mutually_exclusive_group()
    profiles.add_argument("--pgo-use", type=Path, default=ROOT / "config/splitsecond-race-v2.profdata",
                          help="LLVM gameplay profile (default: pinned splitsecond-race-v2, recorded with the lean x87 model)")
    profiles.add_argument("--no-pgo", action="store_true", help="Build without the gameplay profile (A/B control)")
    profiles.add_argument("--pgo-generate", action="store_true",
                          help="Instrument this game's generated code for an on-device LLVM profile")
    parser.add_argument("--no-fast-rep-movs", action="store_true",
                        help="Compile the lifted rep movs loops as generated (A/B control)")
    parser.add_argument("--no-x87-locals", action="store_true",
                        help="Keep the x87 window in the X87_LOCAL_MODULES bodies (A/B control)")
    parser.add_argument("--no-x87-split", action="store_true", help="Keep whole files on the full x87 model instead of single functions (X87_SPLIT_TUS)")
    parser.add_argument("--no-x87-lean", action="store_true",
                        help="Keep the full x87 bookkeeping (tag word, TOP, C1, int64 shadow) in every game TU (A/B control)")
    parser.add_argument("--no-short-form", action="store_true",
                        help="keep the 32-bit address sums, flags at every call and dispatched jumps of the lifted text (guest_address.py)")
    parser.add_argument("--keep-dead-debug-prints", action="store_true",
                        help="Keep the shader-constant debug print loops whose print function is empty (A/B control)")
    parser.add_argument("--no-separate-storage", action="store_true",
                        help="Compile generated code without the guest/register separate-storage promise (A/B control)")
    args = parser.parse_args()
    if args.parallel_guest_build:
        if args.output != ROOT / "build/android/splitsecond-arm64" or args.link_test:
            parser.error("--parallel-guest-build requires its isolated default output")
        args.output = ROOT / "build/parallel-guest/libsplitsecond.so"
    if args.link_test:
        args.host_only = True
        args.shared = True
        args.output = ROOT / "build/link-test/libsplitsecond.so"
    size_opt = os.environ.get("PORT_SIZE_OPT") == "1"
    # Allocator callbacks are semantic sentinels in MojoShader; their addresses
    # must stay distinct even when otherwise-identical code is folded.
    size_link_flags = (["-Wl,--icf=all",
                        "-Wl,--keep-unique=MOJOSHADER_internal_malloc",
                        "-Wl,--keep-unique=MOJOSHADER_internal_free"] if size_opt else [])
    if args.jobs < 1:
        parser.error("--jobs must be positive")
    if args.jobs > 4:
        args.jobs = 4
    if not CLANG.is_file():
        parser.error(f"NDK compiler not found: {CLANG}")
    generated = args.generated.resolve()
    from library_receipt import source_digest, compiled_digest
    receipt_sources = source_digest(ROOT, generated, host_only=args.host_only)
    excluded_names = ()
    if args.shared:
        excluded_names = SHADER_COMPILER_MODULES if args.with_d3dx_reference else STOCK_EXCLUDED_MODULES
    native_d3dx = "d3dx9" in excluded_names or args.host_only
    modules = json.loads((ROOT / "config/modules.json").read_text(encoding="utf-8"))["modules"]
    excluded = [module for module in modules if module["name"] in excluded_names]
    if args.host_only:
        lifted, pinned = [], {}
        args.no_pgo = True
    else:
        lifted, pinned = generated_sources(generated, excluded_names)
    profile = None if args.no_pgo or args.pgo_generate or args.pgo_use is None else args.pgo_use.resolve()
    game_flags = []  # no LTO on lifted code
    if os.environ.get("RECOMP_CALL_FLAGS_ELIDE") == "1":
        game_flags += ["-DRECOMP_CALL_FLAGS_ELIDE"]
    if os.environ.get("RECOMP_X87_PUSH_INDEX_CACHE") == "1":
        game_flags += ["-DRECOMP_X87_PUSH_INDEX_CACHE"]
    if args.pgo_generate:
        game_flags += ["-fprofile-instr-generate"]
    if profile is not None:
        if not profile.is_file():
            parser.error("Gameplay profile is missing; supply --pgo-use or --no-pgo")
        pinned[profile] = sha(profile)
        if profile == ROOT / "config/heavy-v1.profdata":
            metadata = json.loads((ROOT / "config/heavy-v1-profile.json").read_text())
            if pinned[profile] != metadata["profile_sha256"]:
                parser.error("The pinned gameplay profile differs from its metadata")
        if profile in (ROOT / "config/splitsecond-race-v1.profdata", ROOT / "config/splitsecond-race-v2.profdata"):
            metadata = json.loads(profile.with_name(profile.stem + "-profile.json").read_text())
            if pinned[profile] != metadata["profile_sha256"]:
                parser.error("The pinned Split/Second race profile differs from its metadata")
        game_flags += ["-Werror=profile-instr-out-of-date", "-fprofile-instr-use=" + profile.as_posix(),
                       "-DCRASHDAY_PGO_PROFILE_" + pinned[profile]]
    out = args.output.resolve()
    if args.shared and out == (ROOT / "build/android/splitsecond-arm64").resolve():
        out = ROOT / "build/android/libsplitsecond.so"
    out.parent.mkdir(parents=True, exist_ok=True)
    host_inc = out.parent / "host-inc"
    if args.host_only:
        host_inc.mkdir(parents=True, exist_ok=True)
        rows = []
        for module in modules:
            base = int(module["base"], 0)
            exe = 1 if module.get("exe") else 0
            rows.append('{"%s", "%s", 0x%Xu, %d, 0},' % (module["name"], module["file"], base, exe))
        (host_inc / "modules.inc").write_text("\n".join(rows) + "\n", encoding="utf-8")
        from fsr_shaders import generate_fsr1
        generate_fsr1(host_inc)
    if not args.host_only:
        from fsr_shaders import generate_fsr1
        generate_fsr1(generated)
    compiler = subprocess.check_output([str(CLANG), "--version"], text=True)
    common = [
        "--target=aarch64-linux-android26", "-O2", "-fno-strict-aliasing", "-fwrapv",
        "-fvisibility=hidden", "-fPIC", "-ffp-contract=off", "-fno-math-errno", "-g0",
        "-ffile-prefix-map=" + str(ROOT) + "=.",
        "-DRECOMP_X87_WINDOW", "-I" + str(host_inc), "-Iandroid/runtime", "-Iandroid/host", "-I" + str(generated),
        "-Ibuild/third_party/mojoshader",
    ]
    if args.march == "armv8.2-a":
        common += ["-march=armv8.2-a+fp16+dotprod+rcpc"]
    if args.parallel_guest_build:
        common += ["-DVOID_CPU_TLS=1", "-DSS_PARALLEL_GUEST_BUILD=1"]
    if args.vulkan:
        common += ["-DSS_VULKAN_RENDERER=1"]
    else:
        gles_shader_library(host_inc)
    if args.diagnostics:
        common += ["-DRECOMP_TRACE", "-DRECOMP_CALL_DIAG"]
    generated_headers = sorted(generated.rglob("*.h")) if generated.is_dir() else []
    mojo = prepared("mojoshader")
    inputs = hashlib.sha256((str(CLANG) + compiler).encode())
    base_digest = inputs.digest()
    # One reserved guest allocation cannot overlap native VM state. Guest
    # accesses stay volatile, and host calls still publish/reload that state.

    @functools.lru_cache(1)
    def whole_program():
        """Shared analysis, including fresh settings validation on warm game builds."""
        independent = []
        native_math = omit_unused_call_flags = None
        if args.native_math:
            from game_optimizations import flag_independent_entries, omit_unused_call_flags as _omit
            from native_math import native_math as _native_math
            native_math, omit_unused_call_flags = _native_math, _omit
            independent = flag_independent_entries(source.read_bytes() for source in lifted
                                                    if source.parent == generated / "splitsecond")
        x87_texts, x87_receipt = {}, None
        if not args.host_only and not (args.no_x87_locals or native_d3dx):
            x87_texts, x87_receipt = x87_sources(generated, lifted)
        if not args.host_only and any(source.parent == generated / "splitsecond" for source in lifted):
            from fps_hooks import check_fps_sites
            selected = FunctionSources(source for source in lifted if source.parent == generated / "splitsecond")
            check_fps_sites(selected)
            check_hooks(selected, args.jobs)
            from online_hooks import check_online_sources
            check_online_sources(source for source in lifted if source.parent == generated / "splitsecond")
        call_facts = {}
        if not args.host_only and not args.no_short_form:
            import call_facts as facts
            call_facts = facts.load(lifted, [*NATIVE_KERNELS, *(address for address, _ in NATIVE_BLOCKS)])
        if x87_receipt:
            print(f"x87 locals: {x87_receipt['sources']} sources, {x87_receipt['bodies']}", flush=True)
        return types.SimpleNamespace(native_math=native_math, omit_unused_call_flags=omit_unused_call_flags, independent=independent,
                                     x87_texts=x87_texts, x87_receipt=x87_receipt, call_facts=call_facts)

    whole_program_lock = threading.Lock()
    lifted_key = None if args.host_only else lifted_inputs(base_digest, lifted, args)
    tasks = [(source, generated_flags(common, source, generated, not args.no_separate_storage, game_flags, args.fmod_o3, args.cpu_tune))
             for source in lifted]
    x87_lean = not args.no_x87_lean   # the parallel-guest build keeps the window base in a local (recomp_types.h)
    if x87_lean:
        # MIX goes to every generated TU: FIST must not trust the tag word once any TU stops maintaining it.
        tasks = [(source, flags + ["-DRECOMP_X87_LEAN_MIX"] + (["-DRECOMP_X87_LEAN"] if source.parent == generated / "splitsecond"
                  and source.name.startswith("functions_") and source.name not in X87_FULL_TUS else [])) for source, flags in tasks]
    x87_split = x87_lean and not args.no_x87_split
    settings_plan = SettingsPlan(ROOT, generated, out.parent, lifted, pinned, X87_SPLIT_TUS if x87_split else ())
    if x87_split:
        tasks += [(source, flags + ["-DRECOMP_X87_LEAN"]) for source, flags in tasks
                  if source.parent == generated / "splitsecond" and source.name in X87_SPLIT_TUS]
    tasks = [(source, flags + ["-fno-fast-math", "-ffp-contract=off", "-fno-vectorize", "-fno-slp-vectorize"]
              if source.parent.name.lower() == "fmodex" and source.name == "functions_0026.c" else flags)
             for source, flags in tasks]
    settings_plan.validate(tasks)
    for name in HOST_SOURCES + (["image_audit.c"] if args.image_audit else []):
        if not args.vulkan and name in VULKAN_SOURCES:
            continue
        source = ROOT / "android/host" / name
        flags = common + ["-std=gnu11", "-Wall", "-Wno-unused-function", "-Wno-unused-variable"]
        if name == "ss_havok_native.c":
            flags += ["-O3", "-mtune=" + args.cpu_tune, "-ffp-contract=off", "-fno-fast-math",
                      "-frounding-math", "-fno-vectorize", "-fno-slp-vectorize", "-fno-lto"]
        if name == "ss_fmod_native_dsp.c":
            flags += ["-fno-fast-math", "-ffp-contract=off"]
        if args.shared and name in {"main.c", "input.c", "android_main.c", "android_assets.c"}:
            flags.append("-DCRASHDAY_ANDROID_APP")
        if args.shared and name in {"main.c", "pe.c", "d3dx9.c", "d3d9_shader.c", "cdr_shaderlib.c"}:
            pass  # Split/Second SM3 library serves both backends; retain GLES mod fallback.
        if not args.vulkan and name == "cdr_shaderlib.c":
            flags.append("-DSS_GLES_SHADER_LIBRARY")
        if native_d3dx and name in {"pe.c", "d3dx9.c", "d3dx_math.c"}:
            flags.append("-DCRASHDAY_NATIVE_D3DX9")
        if args.image_audit and name in {"pe.c", "core.c"}:
            flags.append("-DSS_IMAGE_AUDIT=1")
        if name == "pe.c" and not args.host_only:
            # A prior host-only build may leave a synthetic modules.inc here.
            # Only the real generated module list belongs in a game build.
            flags = ["-I" + str(generated)] + flags
        if args.rt_check and name.startswith("d3d9_"):
            flags.append("-DVOID_RT_CHECK")
        tasks.append((source, flags))
    tasks.append((ROOT / "android/launcher/native/zipmount.c", common + ["-std=gnu11", "-Wall"]))   # files.c: the game in its ZIP
    mojo_flags = common + [
        "-w", "-DMOJOSHADER_EFFECT_SUPPORT", "-DMOJOSHADER_FLIP_RENDERTARGET", "-DMOJOSHADER_DEPTH_CLIPPING",
        "-DSUPPORT_PROFILE_HLSL=0", "-DSUPPORT_PROFILE_ARB1=0", "-DSUPPORT_PROFILE_ARB1_NV=0",
        "-DSUPPORT_PROFILE_METAL=0", "-DSUPPORT_PROFILE_SPIRV=0", "-DSUPPORT_PROFILE_GLSPIRV=0",
        "-DSUPPORT_PROFILE_GLSL120=0",
    ]
    for name in MOJO_SOURCES:
        tasks.append((mojo / name, mojo_flags))

    if args.link_test:
        tasks.append((write_link_stubs(out.parent), common + ["-std=gnu11"]))

    native_applied = set()
    header_digests, quick_keys = {}, {}

    def digest_now(path):
        return sha(ROOT / path) if (ROOT / path).is_file() else None

    def header_digest(path):
        """An object is reused while every file it includes is the same, so a host header does not rebuild the lifted code."""
        path = os.path.normcase(os.path.abspath(ROOT / path))
        if path not in header_digests:
            header_digests[path] = digest_now(path)
        return header_digests[path]

    # Read before the first compiler run: a header edited during the build must not be recorded as the one clang saw.
    for folder in (ROOT / "android", host_inc, mojo, generated):
        for path in folder.rglob("*"):
            if path.suffix in {".h", ".inc"}:
                header_digest(path)

    def compile_one(task):
        source, flags = task
        observation = None
        game = source.parent == generated / "splitsecond"
        rewritten = source.is_relative_to(generated) and source != generated / "dispatch.c"
        relative = source.relative_to(ROOT)
        split = x87_split and source.parent == generated / "splitsecond" and source.name in X87_SPLIT_TUS
        lean_part = split and "-DRECOMP_X87_LEAN" in flags
        suffix = "_lean" if lean_part else ""
        obj = out.parent / "obj" / relative.with_name(relative.stem + suffix + ".o")
        obj.parent.mkdir(parents=True, exist_ok=True)
        stamp = obj.with_suffix(".json")
        extra, stale_profile = b"", False
        quick, native, matches, cached = None, set(), {}, {}
        if not args.rebuild and stamp.exists() and obj.exists():
            cached = json.loads(stamp.read_text(encoding="utf-8"))

        def reusable():
            # A source including only NDK headers has a valid empty map; an empty digest marks a header that was not settled.
            return cached.get("object") == sha(obj) and isinstance(cached.get("headers"), dict) and \
                all(value and header_digest(path) == value for path, value in cached["headers"].items())

        if rewritten and lifted_key:
            # Never grant settings credit from a stamp. Recompute even for exact object reuse.
            if not game:
                quick = hashlib.sha256(lifted_key + (relative.as_posix() + suffix + json.dumps(flags)).encode()).hexdigest()
                if cached.get("quick") == quick and reusable():
                    native_applied.update(tuple(key) if isinstance(key, list) else key for key in cached["native"])
                    return obj, True, None
            with whole_program_lock:
                program = whole_program()
        text = source.read_bytes()
        if game:
            settings_plan.check_input(source, text)
        compile_source, compile_flags = source, flags
        if args.shared and source == generated / "dispatch.c":
            text = stock_dispatch(text, excluded)
            compile_source = out.parent / "patched" / relative
            compile_source.parent.mkdir(parents=True, exist_ok=True)
            compile_source.write_bytes(text)
        if rewritten:
            original_text = text
            if game:
                import settings_pipeline
                settings_pipeline.check_peers(source, original_text)
            if args.native_math and source.parent == generated / "splitsecond":
                from game_presentation import presentation
                text = presentation(text)
                text = program.omit_unused_call_flags(program.native_math(text), program.independent)
            text = program.x87_texts.get(source, text)
            transformed = text if args.no_fast_rep_movs else fast_rep_movs(text)
            if source.parent == generated / "splitsecond" and not args.keep_dead_debug_prints:
                transformed = skip_dead_debug_prints(transformed)
            if source.parent == generated / "splitsecond":
                transformed = release_stores(transformed, native)
            if source.parent == generated / "binkw32":
                transformed = atomic_lock_ops(transformed)
            if source.parent == generated / "splitsecond":
                from lift_splitsecond import hook_pad_labels
                before_pad_labels = transformed
                transformed = hook_pad_labels(0, transformed.decode("utf-8")).encode("utf-8")
                stale_profile |= (transformed != before_pad_labels or b"ss_pad_dictionary(" in transformed)
            if game:
                if source.name == "functions_0019.c":
                    transformed = menu_dispatch.instrument_menu_dispatch(transformed)
                    stale_profile = True
                transformed, projection = settings_pipeline.prepare(
                    source, original_text, transformed, program.call_facts)
            elif program.call_facts:
                transformed = guest_address.fold(transformed, program.call_facts[source.parent.name])
            if source.parent == generated / "splitsecond":
                from port_settings_hooks import settings_hooks
                from fps_hooks import fps_hooks
                from online_hooks import online_hooks
                before_settings = transformed
                projected = projection.output if projection else before_settings
                transformed = settings_hooks(projected, matches=matches, defer_qa=True)
                settings_pipeline.verify(source, projection, transformed, matches)
                after_settings = transformed
                transformed = online_hooks(transformed, source.name)
                transformed = fps_hooks(transformed)
                stale_profile |= (transformed != before_settings or b"ss_port_qa_value(" in transformed
                                  or b"ss_port_progress_begin();" in transformed or b"ss_online_" in transformed)
                lifted_only, transformed = transformed, native_kernels(transformed, native)
                native_applied.update(native)
                stale_profile |= transformed != lifted_only
                parent = transformed
                settings_pipeline.verify(source, projection, parent, matches, final=True)
            if split:
                transformed = x87_part(transformed, lean_part)
                verify_x87_part(parent, transformed, lean_part)
                settings_pipeline.verify_child(source, projection, transformed, lean_part)
            if transformed != original_text:
                text = transformed
                compile_source = out.parent / "patched" / source.relative_to(generated).with_name(source.stem + suffix + ".c")
                compile_source.parent.mkdir(parents=True, exist_ok=True)
                if game and (compile_source.exists() or compile_source.is_symlink()):
                    distinct_sources([compile_source])
                compile_flags = flags + ["-I" + str(source.parent)]
            if game:
                observation = settings_plan.observe(source, lean_part, original_text, before_settings,
                                                     after_settings, parent, matches, compile_source, text)
            if compile_source != source:
                if not compile_source.is_file() or compile_source.read_bytes() != text:
                    compile_source.write_bytes(text)
        if source == generated / "dispatch.c":
            extra = b"".join(path.read_bytes() for path in generated_headers)
        elif source.parent.parent == generated and (source.parent / "functions.h").is_file():
            extra = (source.parent / "functions.h").read_bytes()
        if source.parent == ROOT / "android/host" and source.suffix in {".c", ".cpp"}:
            includes = set(re.findall(r'^\s*#include\s+"([^"]+\.inc)"', source.read_text(encoding="utf-8"), re.M))
            if "d3d9_thread_check.inc" in includes or args.rt_check and source.name.startswith("d3d9_"):
                includes.add("d3d9_thread_check.inc")
            for include in sorted(includes):
                path = source.parent / include
                if not path.is_file():
                    path = host_inc / include
                if not path.is_file():
                    path = generated / include
                if not path.is_file():
                    continue   # the other branch of an #ifdef (cdr_shaderlib.c); clang stops if it needs the file
                extra += include.encode() + path.read_bytes()
                if include == "d3d9_progpack.inc":
                    extra += (source.parent / "program_pack.bin").read_bytes()   # .incbin
        # ss_port_intro_skip (0007), the menu touch and boot list hooks (0041, 0006) and
        # the native kernels in five more units are inserted in lifted functions. The
        # counters of the changed functions no longer match; the rest of these units
        # and all others stay on PGO. Read-side settings hooks and their scoped
        # progress builders likewise retain profile data only where it matches.
        if args.pgo_allow_stale or stale_profile or (source.parent.name == "splitsecond" and
                source.name in {"functions_0006.c", "functions_0007.c", "functions_0041.c"}):
            compile_flags = ["-Wno-profile-instr-out-of-date" if f == "-Werror=profile-instr-out-of-date" else f for f in compile_flags]
        identity = json.dumps([relative.as_posix(), suffix]).encode() if game else b""
        digest = hashlib.sha256(base_digest + identity + text + json.dumps(compile_flags).encode() + extra).hexdigest()
        if quick:
            quick_keys[stamp] = quick
        entry = {"input": digest, "quick": None, "native": sorted(native, key=str)}
        if cached.get("input") == digest and reusable():
            cached.pop("matches", None)
            stamp.write_text(json.dumps({**cached, **entry}), encoding="utf-8")
            return obj, True, observation
        depends = obj.with_suffix(".d")
        result = subprocess.run([str(CLANG), *compile_flags, "-MD", "-MF", str(depends), "-c", str(compile_source), "-o", str(obj)],
                                cwd=ROOT, text=True, capture_output=True)
        if result.returncode:
            raise RuntimeError(f"compile failed: {relative}\n{result.stdout}{result.stderr}"[-12000:])
        if result.stderr:
            print(result.stderr.rstrip(), flush=True)
        used = {path: header_digest(path) for path in included_files(depends.read_text(encoding="utf-8"), compile_source)}
        if any(digest_now(path) != value for path, value in used.items()):
            used = None   # edited since the build began, nobody knows which text clang read: the next build compiles this again
        stamp.write_text(json.dumps({**entry, "object": sha(obj), "headers": used}), encoding="utf-8")
        return obj, False, observation

    def keep_quick_keys():
        """Last, also after a failed build: a key stands for tools, tables and texts that were the same from start to end."""
        if quick_keys and lifted_inputs(base_digest, lifted, args) != lifted_key:
            print("tools, config or lifted texts changed during the build: the next one checks every lifted text again", flush=True)
            return
        for stamp, quick in quick_keys.items():
            if stamp.is_file():
                stamp.write_text(json.dumps({**json.loads(stamp.read_text(encoding="utf-8")), "quick": quick}), encoding="utf-8")

    monitor = BuildMemoryMonitor()
    monitor.start()
    objects, cached = [], 0
    with contextlib.ExitStack() as last, ThreadPoolExecutor(max_workers=args.jobs) as pool:
        last.callback(keep_quick_keys)
        futures = {pool.submit(compile_one, task): task for task in tasks}
        for index, future in enumerate(as_completed(futures), 1):
            task = futures[future]
            try:
                obj, reused, observation = future.result()
                settings_plan.accept(task, obj, observation)
            except BaseException:
                for pending in futures:
                    pending.cancel()
                raise
            objects.append(obj)
            cached += reused
            if index % 25 == 0 or index == len(tasks):
                print(f"compiled {index}/{len(tasks)} ({cached} cached)", flush=True)
    if args.host_only and not args.link_test:
        monitor.stop()
        print(f"host-only: compiled {len(objects)} objects ({cached} cached)")
        return
    if not args.host_only:
        check_native_applied(native_applied)
        from port_settings_hooks import check_matches
        check_matches(settings_plan.counts())
        if lifted_inputs(base_digest, lifted, args) != lifted_key:
            raise ValueError("Lifted inputs, settings tools or config changed; rerun the build")
    if any(sha(path) != digest for path, digest in pinned.items()):
        raise ValueError("Generated module input or gameplay profile changed during compilation")
    response = out.parent / "link.rsp"
    response.write_text("\n".join('"' + path.as_posix() + '"' for path in sorted(objects)), encoding="utf-8")
    subprocess.run([
        str(CLANG), "--target=aarch64-linux-android26",
        "-Wl,-z,max-page-size=16384",
        "-Wl,--error-limit=0", "-Wl,-z,defs", "-Wl,--build-id=sha1", *size_link_flags,
        "-Wl,--pack-dyn-relocs=android",   # 160,000 pointers of the dispatch tables: 3 MB of records become 0.2 MB (Android 6 and later)
        # Second name for void_cpu_global.c_st_win; the offset is checked by a _Static_assert in recomp_types.h.
        *(["-Wl,--defsym=void_x87_win=void_cpu_global+464"] if x87_lean and not args.parallel_guest_build else []),
        *(["-fprofile-instr-generate"] if args.pgo_generate else []),
        *(["-shared"] if args.shared else []), "@" + str(response),
        "-o", str(out), "-lm", "-ldl", "-llog", "-landroid", "-lEGL", "-lGLESv3", *(["-lvulkan"] if args.vulkan else []), "-laaudio", "-lOpenSLES", "-lz",
    ], cwd=ROOT, check=True)
    peak_ram = monitor.stop()
    undefined = check_undefined(CLANG, out) if args.link_test else None
    receipt_path = out.with_suffix(".json")
    if whole_program.cache_info().currsize or not receipt_path.is_file():
        program = whole_program()
        facts = {"flag_independent_entries": len(program.independent), "x87_locals": program.x87_receipt,
                 "short_form": {name: {key: len(value) for key, value in found.items()} for name, found in program.call_facts.items()}}
    else:   # nothing lifted was rebuilt: the facts of the last build are the ones of this one
        last = json.loads(receipt_path.read_text(encoding="utf-8"))
        facts = {key: last.get(key) for key in ("flag_independent_entries", "x87_locals", "short_form")}
    receipt = {
        "image_audit": bool(args.image_audit), "source_sha256": receipt_sources,
        "compiled_sha256": compiled_digest(out.parent / "patched"),
        "peak_ram_bytes": peak_ram, "so_size_bytes": out.stat().st_size,
        "link_test": args.link_test, "undefined_symbols": undefined,
        "output": str(out), "sha256": sha(out), "compiler": compiler,
        "target": "aarch64-linux-android26", "cflags": common, "sources": len(tasks),
        "cached": cached, "generated": str(generated), "shared": args.shared, "vulkan": args.vulkan, "stock_shaders": True, "shader_library": "Split/Second SM3 (1285)",
        "d3dx_reference": not native_d3dx,
        "size_opt": size_opt, "size_opt_link_flags": size_link_flags,
        "fast_rep_movs": not args.no_fast_rep_movs,
        "separate_storage": not args.no_separate_storage,
        "generated_storage": "guest-object" if not args.no_separate_storage else "unrestricted",
        "game_cflags": game_flags, "game_native_math": bool(args.native_math), **facts, "x87_lean": x87_lean, "x87_split": x87_split,
        "profile_sha256": pinned[profile] if profile is not None else None,
        "cpu_tune": args.cpu_tune, "march": args.march, "pgo_generate": bool(args.pgo_generate), "fmod_o3": bool(args.fmod_o3),
        "whole_game": "NOT YET VERIFIED",
    }
    if args.parallel_guest_build:
        receipt["parallel_guest_build"] = True
    if source_digest(ROOT, generated, host_only=args.host_only) != receipt_sources:
        raise ValueError("Lifted/host sources changed during the library build; rebuild before packaging.")
    receipt_path.write_text(json.dumps(receipt, indent=2) + "\n", encoding="utf-8")
    print(json.dumps(receipt, indent=2))


if __name__ == "__main__":
    main()
