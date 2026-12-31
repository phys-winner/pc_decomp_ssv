# copied from crashday/tools/lift_crashday.py on 2026-12-05, adapted for split_second_pc
"""Lift pinned Split/Second PE images to C. Original files are read-only inputs."""
import argparse
import hashlib
import json
from pathlib import Path
import sys
import time

import pefile

from lift_game import collect_functions, emit_dispatch, emit_functions, analyze_pe, build_iat_map
from pe_rebase import rebase_image
from fmod_dsp_adapters import adapt as adapt_fmod_native
from havok_native_adapter import adapt as adapt_havok_native
from native_lib_adapter import adapt as adapt_native_lib
from livery_adapter import adapt as adapt_livery

ROOT = Path(__file__).resolve().parents[1]

# Hook mechanism kept from Crashday. Each entry is
# (module name, address, function(address, text) -> text).
# apply_host_adapter is invoked once per generated TU with address 0, the same
# whole-file splice FMOD DSP markers use. Address 0 means "scan this TU".

def hook_intro_skip(address, text):
    """P8f: at 0x00418841 force the boot-playlist fade when PORT_SKIP_INTRO=1.

    Guest -skipintro is unsafe on this image. ss_port_intro_skip lives in ss_stubs.c.
    """
    label = "L_00418841:\n"
    call = "    if (ss_port_intro_skip(esi)) ebp = 1; /* PORT_SKIP_INTRO: 0x00418841 */\n"
    if label not in text or call in text:
        return text
    # Label definitions are line-start. gotos are "goto L_00418841".
    text = text.replace("\n" + label, "\n" + label + call)
    extern = "extern int ss_port_intro_skip(uint32_t playlist);\n"
    if extern not in text:
        include = '#include "functions.h"\n'
        if include not in text:
            raise ValueError("intro-skip hook: functions.h include missing")
        text = text.replace(include, include + extern, 1)
    return text


def hook_ai_fps(address, text):
    ctor = 'L_00519D70:\n'
    if ctor in text:
        text = text.replace(ctor, ctor + '    port_fps_ai_reset(ecx);\n', 1)
        text = text.replace('#include \"functions.h\"\n', '#include \"functions.h\"\nextern void port_fps_ai_reset(uint32_t);\n', 1)
    marker = 'L_0051AA10:\n'
    if marker not in text:
        return text
    text = text.replace('    RECOMP_ENTER(0x0051AA10u);',
                        '    uint32_t fps_car;\n    RECOMP_ENTER(0x0051AA10u);', 1)
    text = text.replace(marker, marker +
        '    fps_car = ecx;\n    if (port_fps_skip_ai(ecx, &eax)) { esp += 12; RECOMP_REGS_OUT(); return; }\n', 1)
    marker = 'L_0051AE22:\n'
    if marker not in text:
        raise ValueError('AI FPS epilogue missing')
    text = text.replace(marker, marker + '    port_fps_ai_result(fps_car, eax);\n', 1)
    include = '#include "functions.h"\n'
    return text.replace(include, include + 'extern int port_fps_skip_ai(uint32_t, uint32_t *);\nextern void port_fps_ai_result(uint32_t, uint32_t);\n', 1)


def hook_scheduler_fps(address, text):
    old = '    if (CMP_L(_flag_a, _flag_b)) goto L_00558A03; /* 0x005589FD: jl 0x558a03 */'
    if old not in text:
        return text
    text = text.replace(old, '    if (port_fps_scheduler_active() || CMP_L(_flag_a, _flag_b)) goto L_00558A03; /* 0x005589FD */', 1)
    return text.replace('#include "functions.h"\n', '#include "functions.h"\nextern int port_fps_scheduler_active(void);\n', 1)

def hook_rewind_rings(address, text):
    from fps_hooks import fps_hooks
    return fps_hooks(text)

def hook_slowmo_fps(address, text):
    """Race tick consumer 0x4B5080 forces ONE tick per frame while the
    single-player crash-cam / HUD slow-down flags are set (stock slow-mo =
    1 tick per 30 Hz frame = 0.5x). Report it so the > 30 scheduler can pace
    those frames like stock (fps_unlock.c port_fps_slowmo_mark)."""
    marker = 'L_004B512D:\n'
    call = '    port_fps_slowmo_mark(); /* 0x004B512D: slow-mo forces 1 tick */\n'
    if marker not in text or call in text:
        return text
    text = text.replace(marker, marker + call, 1)
    # Diagnostics: tick argument and final tick count of 0x4B5080 per call.
    arg_line = '    edi = MEM32(esp + 0x40); /* 0x004B50E0: mov edi, dword ptr [esp + 0x40] */\n'
    final_marker = 'L_004B5155:\n'
    if arg_line in text and final_marker in text:
        text = text.replace(arg_line, arg_line + '    port_fps_race_arg(edi);\n', 1)
        text = text.replace(final_marker, final_marker + '    port_fps_race_final(edi);\n', 1)
    return text.replace('#include "functions.h"\n', '#include "functions.h"\nextern void port_fps_slowmo_mark(void);\n'
                        'extern void port_fps_race_arg(uint32_t);\nextern void port_fps_race_final(uint32_t);\n', 1)

def hook_jobwait_native(address, text):
    # Only JobStream dequeue and scheduler condition waits; all other users
    # of 409A20 retain the original protocol and wait fairness.
    changed = False
    for pc in (0xA190D3, 0xA18D69):
        old = f'    RECOMP_CALL(sub_00409A20); /* 0x{pc:08X}: call 0x409a20 */'
        new = f'    RECOMP_CALL(ss_jobwait_dispatch); /* native JobStream wait 0x{pc:08X} */'
        if old in text:
            text = text.replace(old, new)
            changed = True
    decl = 'extern void ss_jobwait_dispatch(void);\n'
    if changed and decl not in text:
        text = text.replace('#include "functions.h"\n', '#include "functions.h"\n' + decl, 1)
    return text


def hook_sleep_trace(address, text):
    """Restore original return PCs only at pinned game Sleep import sites.

    Include cached-register imports in the scheduler and startup loader. No
    global call-protocol change or synthetic return-PC inference at runtime.
    """
    import re
    wrappers = {}
    def replace(m):
        operand, pc_text = m.group(1), m.group(2)
        pc = int(pc_text, 16)
        if operand == 'MEM32(0xB9B120)':
            target, size = 'MEM32(0xB9B120)', 6
        elif pc in (0x5589D5, 0x558A01) and operand == 'ebx':
            target, size = 'g_ebx', 2
        elif pc == 0x4795A2 and operand == 'edi':
            target, size = 'g_edi', 2
        else:
            return m.group(0)
        name = f'ss_sleep_site_{pc:08X}'
        wrappers[name] = f'static void {name}(void) {{ ss_sleep_import(0x{pc+size:08X}u, {target}); }}\n'
        return f'    RECOMP_CALL({name}); /* sleep import 0x{pc:08X} */'
    text = re.sub(r'    RECOMP_ICALL\((.*?)\); /\* 0x([0-9A-F]{8}): call .*? \*/', replace, text)
    def parent(m):
        pc = int(m.group(1), 16)
        name = f'ss_sleep_parent_{pc:08X}'
        wrappers[name] = f'static void {name}(void) {{ ss_sleep_parent_call(0x{pc+5:08X}u); }}\n'
        return f'    RECOMP_CALL({name}); /* sleep parent 0x{pc:08X} */'
    text = re.sub(r'    RECOMP_CALL\(sub_00405CE0\); /\* 0x([0-9A-F]{8}): call 0x405ce0 \*/', parent, text)
    tick_marker = '    PUSH32(esp, esi); /* 0x00558A2C: push esi */'
    tick_sample = '    ss_sleep_tick_sample(esi); /* observe finalized simulation tick argument */\n'
    if tick_marker in text and tick_sample not in text:
        text = text.replace(tick_marker, tick_sample + tick_marker, 1)
        text = text.replace('#include "functions.h"\n', '#include "functions.h"\nextern void ss_sleep_tick_sample(uint32_t);\n', 1)
    if wrappers:
        declarations = 'extern void ss_sleep_import(uint32_t, uint32_t);\nextern void ss_sleep_parent_call(uint32_t);\n' + ''.join(wrappers.values())
        anchor = '#include "functions.h"\n'
        if anchor + 'extern void ss_sleep_tick_sample(uint32_t);\n' in text:
            anchor += 'extern void ss_sleep_tick_sample(uint32_t);\n'
        text = text.replace(anchor, anchor + declarations, 1)
    return text


def hook_pad_labels(address, text):
    """Typed pad names and the prompt movie's existing key-cap fields."""
    include = '#include "functions.h"\n'
    declaration = ('extern uint32_t ss_pad_dictionary(uint32_t, int);\n'
                   'extern uint32_t ss_pad_binding_key(uint32_t, uint32_t);\n'
                   'extern uint32_t ss_pad_pov_key(uint32_t, uint32_t);\n'
                   'extern uint32_t ss_pad_hud_record(uint32_t);\n'
                   'extern unsigned ss_pad_source_get(void);\n'
                   'extern void ss_pad_prompts_frame(void);\n')
    sites = {
        'L_00A15DF0': '    { uint32_t pad_name = ss_pad_dictionary(MEM32(esp + 4), 0); if (pad_name) { eax = pad_name; esp += 8; RECOMP_REGS_OUT(); return; } }\n',
        'L_0040DF80': '    { uint32_t pad_key = ss_pad_binding_key(MEM32(esp + 4), MEM32(esp + 8)); if (pad_key) { eax = pad_key; esp += 16; RECOMP_REGS_OUT(); return; } }\n',
        'L_00561F78': '    MEM32(esp + 0x10) = ss_pad_hud_record(MEM32(esp + 0x10));\n',
        'L_0044ED8B': '    if (MEM32(ecx + 0xC) == 2) edx = ss_pad_pov_key(edx, MEM32(ecx + 0x10));\n',
        'L_00562148': '    if (ss_pad_source_get() == 2 && MEM32(eax + ecx + 0xC) == 2) esi = ss_pad_pov_key(esi, MEM32(eax + ecx + 0x10));\n',
        'L_004D61B0': '    RECOMP_REGS_OUT(); ss_pad_prompts_frame(); RECOMP_REGS_IN();\n',
        'L_004D6559': '    RECOMP_REGS_OUT(); ss_pad_prompts_frame(); RECOMP_REGS_IN();\n',
    }
    changed = False
    for label, line in sites.items():
        head = '\n' + label + ':\n'
        if head in text and head + line not in text:
            text = text.replace(head, head + line, 1)
            changed = True
    # Controls rows always name the selected physical object, even after a touch scroll.
    call = '    RECOMP_CALL(sub_00A15DF0); /* 0x0044EDD5: call 0xa15df0 */\n    RECOMP_FLAGS_IN();\n'
    line = '    { uint32_t pad_name = ss_pad_dictionary(MEM32(esp - 4), 1); if (pad_name) eax = pad_name; }\n'
    if call in text and call + line not in text:
        text = text.replace(call, call + line, 1)
        changed = True
    if changed and declaration not in text:
        if include not in text:
            raise ValueError('pad-label hook: functions.h include missing')
        text = text.replace(include, include + declaration, 1)
    return text


def hook_menu_touch(address, text):
    """Both exits of 004D6150: touch in the menus, text fields, title step. Entry of 004183D0: no boot films (ss_ui_touch.c)."""
    frame, boot = "ss_ui_frame(esi)", "ss_ui_boot_next(ecx)"
    for label, call in (("L_004D61B0", frame), ("L_004D6559", frame), ("L_004183D0", boot)):
        head = f"\n{label}:\n"
        line = f"    RECOMP_REGS_OUT(); {call}; RECOMP_REGS_IN(); /* menu touch */\n"
        if head not in text or line in text.split(head, 1)[1].split('\nL_', 1)[0]:
            continue
        text = text.replace(head, head + line, 1)
        extern = f"extern void {call.split('(')[0]}(uint32_t);\n"
        if extern not in text:
            text = text.replace('#include "functions.h"\n', '#include "functions.h"\n' + extern, 1)
    return text


def hook_camera(address, text):
    """Screens wider than 16:9: Hor+, flat Flash movies and icons in their own proportions; the option field_of_view
    of the driving cameras (ss_camera.c)."""
    import re
    wider = "_xmm[0].f32[0] *= ss_view_wider();"
    for site, call in (("0x00793570: movss xmm0", "_xmm[0].f32[0] = ss_view_aspect(_xmm[0].f32[0]);"),  # shape of every view of a race
                       ("0x004515F0: fmul", "_st[0] *= ss_view_wider();"),                              # camera of the menus
                       ("0x00AAC360: mulss xmm0", "_xmm[0].f32[0] = ss_driving_view_angle(_xmm[0].f32[0]);"),
                       ("0x00AAB51D: mulss xmm0", wider),                                               # box that keeps the chase camera out of walls
                       ("0x004B46D6: mulss xmm0", wider), ("0x004B4D15: mulss xmm0", wider),            # sectors loaded for the coming camera
                       ("0x005370AD: fstp", "ss_flash_place(edi);"), ("0x0053735C: mov eax", "ss_flash_place(esi);"), # a flat Flash movie is about to be drawn
                       ("0x00535240: sub esp", "ss_flash_frame(esp + 0x94u);"), ("0x0053519E: movss", "ss_flash_edge(esp + 0xCu);"),
                       ("0x0055E90A: fmul", "_st[0] /= ss_view_wider();"),                              # power play icons: size by the height, not the width
                       ("0x0055CE87: fsub", "_st[0] *= ss_view_wider();"), ("0x0055CEC0: fistp", "g_st_i64[0] = 0; _st[0] = ss_flash_icon_left(esi);"),
                       ("0x0056970C: divss xmm0", "_xmm[0].f32[0] /= ss_view_wider();")):               # names over the cars
        if "/* " + site not in text:
            continue
        name = re.search(r"ss_\w+", call).group(0)
        line = "    " + call + "\n"
        text, found = re.subn(r"(/\* " + re.escape(site) + r"[^\n]*\n)(?!" + re.escape(line) + ")", lambda m: m.group(1) + line, text)
        extern = {"ss_view_wider": "extern float ss_view_wider(void);\n", "ss_flash_place": "extern void ss_flash_place(uint32_t);\n",
                  "ss_flash_frame": "extern void ss_flash_frame(uint32_t);\n", "ss_flash_edge": "extern void ss_flash_edge(uint32_t);\n",
                  "ss_flash_icon_left": "extern double ss_flash_icon_left(uint32_t);\n"}.get(name, f"extern float {name}(float);\n")
        if found and extern not in text:
            text = text.replace('#include "functions.h"\n', '#include "functions.h"\n' + extern, 1)
    return text


def hook_screen_particles(text):
    """Use the bound picture for both viewport calls of the late particle pass."""
    head = "void sub_004B6100(void) {"
    if head not in text:
        return text
    begin = text.index(head)
    end = text.index("\n}", begin)
    marker = "/* 0x004B6134: mov edi, dword ptr [eax] */"
    if text.count(marker, begin, end) != 1:
        raise ValueError("screen particles: GBuffer_RT lookup changed")
    at = text.index("\n", text.index(marker, begin, end), end) + 1
    # 004B871A has already bound the finished picture. 00513B83 records it at
    # display+1c, also the default of 00793930. GBuffer_RT can be smaller.
    # Keep each player's original normalized rectangle, including split screen.
    newline = "\r\n" if text[at - 2:at] == "\r\n" else "\n"
    code = ("    { uint32_t target = MEM32(MEM32(0xD57DA8) + 0x1C);"
            " if (target) edi = target; }" + newline)
    if text.startswith(code, at):
        return text
    return text[:at] + code + text[at:]


def hook_scene(address, text):
    """The 3D picture has a size of its own, the finished picture the screen's (ss_scene.c)."""
    import re
    width, height = "MEM32(0x00D4BE58u);", "MEM32(0x00D4BE5Cu);"
    frame = "    RECOMP_REGS_OUT(); ss_scene_frame(ecx); RECOMP_REGS_IN();\n"  # a frame begins: a new size
    for site in ("0x00455E54", "0x004B1B0E", "0x004B7933", "0x004B7D4A"):
        if "/* " + site + ": call 0x50e440" in text:
            text = re.sub(r"(?<!" + re.escape(frame) + r")(?m:^)(    [^\n]*/\* " + site + ": call)", lambda m: frame + m.group(1), text)
            if "extern void ss_scene_frame(uint32_t);\n" not in text:
                text = text.replace('#include "functions.h"\n', '#include "functions.h"\nextern void ss_scene_frame(uint32_t);\n', 1)
    for site, call in (("0x00A07157: mov byte", "ss_scene_extent();"), ("0x00A071AE: mov eax", "ss_scene_graph(eax);"),  # size of the render graph, which one
                       ("0x00A0760F: mov edi", "edi = ss_scene_front(0); ebx = ss_scene_front(1);"),         # its last node
                       ("0x00A076D9: mov ecx", "ecx = ss_scene_front(0);"), ("0x00A076E4: mov edx", "edx = ss_scene_front(1);"),
                       ("0x00AE8605: mov eax", "RECOMP_REGS_OUT(); ss_scene_targets(); RECOMP_REGS_IN(); eax = MEM32(0xD53510);"),  # targets of the effects
                       ("0x00493DE9: mov ecx", "edi = ss_scene_first(esi, edi);"), ("0x00493E3E: mov ecx", "edi = ss_scene_second(esi, ebx, edi);"),
                       ("0x00492368: mov ebx", "ebx = " + height), ("0x0049236D: mov edi", "edi = " + width),  # steps of the blurs
                       ("0x00496D52: mov edi", "edi = " + width), ("0x00496D55: mov ebx", "ebx = " + height),
                       ("0x00498468: mov ebx", "ebx = " + height), ("0x0049846D: mov edi", "edi = " + width),
                       ("0x0048EFC7: mov eax", "eax = " + width), ("0x0048EFCA: mov edx", "edx = " + height),
                       ("0x0079F2BC: mov edi", "edi = " + height), ("0x0079F2BF: mov eax", "eax = " + width),
                       ("0x00ADF7FC: mov edi", "edi = " + height), ("0x00ADF7FF: mov eax", "eax = " + width),
                       ("0x00891A9F: cvtsi2ss xmm1", "_xmm[1].f32[0] = (float)(int32_t)" + width),             # half a pixel of the shadow mask
                       ("0x00891AA4: cvtsi2ss xmm3", "_xmm[3].f32[0] = (float)(int32_t)" + height),
                       ("0x00889035: mov edx", "edx = " + width), ("0x00889040: mov edx", "edx = " + height),  # size the lighting works with
                       ("0x004AC967: mov edx", "edx = " + width), ("0x004AC974: mov eax", "eax = " + height)):
        if "/* " + site not in text:
            continue
        line = "    " + call + "\n"
        text, found = re.subn(r"(/\* " + re.escape(site) + r"[^\n]*\n)(?!" + re.escape(line) + ")", lambda m: m.group(1) + line, text)
        for name, extern in (("ss_scene_extent", "extern void ss_scene_extent(void);\n"), ("ss_scene_front", "extern uint32_t ss_scene_front(int);\n"),
                             ("ss_scene_graph", "extern void ss_scene_graph(uint32_t);\n"), ("ss_scene_targets", "extern void ss_scene_targets(void);\n"),
                             ("ss_scene_first", "extern uint32_t ss_scene_first(uint32_t, uint32_t);\n"),
                             ("ss_scene_second", "extern uint32_t ss_scene_second(uint32_t, uint32_t, uint32_t);\n")):
            if found and name in call and extern not in text:
                text = text.replace('#include "functions.h"\n', '#include "functions.h"\n' + extern, 1)
    return hook_screen_particles(text)


HOST_HOOKS = [("splitsecond", 0, adapt_livery), ("splitsecond", 0, adapt_havok_native), ("splitsecond", 0, adapt_native_lib), ("splitsecond", 0, hook_intro_skip), ("splitsecond", 0, hook_menu_touch), ("splitsecond", 0, hook_camera), ("splitsecond", 0, hook_scene), ("splitsecond", 0, hook_ai_fps),
              ("splitsecond", 0, hook_scheduler_fps), ("splitsecond", 0, hook_slowmo_fps), ("splitsecond", 0, hook_rewind_rings), ("splitsecond", 0, hook_jobwait_native),
              ("splitsecond", 0, hook_sleep_trace), ("splitsecond", 0, hook_pad_labels)]


def catalog_options(spec):
    # Catalog addresses are independent of the clean image's reverted patch bytes.
    path = ROOT / 'config' / (spec['name'] + '.functions.json')
    document = json.loads(path.read_text()) if path.exists() else {}
    catalog = document.get('functions', [])
    options = dict(pointer_entries=None, reject_catalog=True,
                   jump_tables={int(a, 0): n for a, n in document.get('jump_tables', {}).items()})
    if spec['name'] == 'splitsecond':
        options.update(code_ranges=[(0x401000, 0xB9AEE1), (0x1181000, 0x1970A00), (0x19758D0, 0x1977880)],
                       excluded_entries={0x1E17078}, pointer_entries=())
        # P1d can add recovered native replacements in .ssport; the VM gate stays excluded.
        pe = pefile.PE(str(module_source(spec)), fast_load=True)
        for section in pe.sections:
            if section.Name.rstrip(b'\0') == b'.ssport' and section.Characteristics & 0x20000000:
                lo = pe.OPTIONAL_HEADER.ImageBase + section.VirtualAddress
                options['code_ranges'].append((lo, lo + section.Misc_VirtualSize))
        pe.close()
    options['excluded_entries'] = set(options.get('excluded_entries', ())) | {int(a, 0) for a in document.get('excluded_bogus_entries', [])}
    return catalog, options


def digest(raw):
    return hashlib.sha256(raw).hexdigest()


def hook_fmod_results(text):
    """Keep the shipped FMOD results visible, once per API/error in the host."""
    import re
    # C exports and their C++ targets; game and Event DLL use both forms.
    apis = {0x10002072: 0, 0x1004BB86: 0, 0x10001FEE: 1, 0x1004BB2C: 1,
            0x10002195: 2, 0x1004BC46: 2, 0x100021DC: 3, 0x1004BC73: 3,
            0x10002030: 4, 0x1004BB59: 4, 0x100020AD: 5, 0x1004BBAD: 5}
    changed = False
    def instrument(match):
        nonlocal changed
        va = int(match[1], 16)
        body = match[0]
        if va not in apis:
            return body
        call = f'    if (eax) ss_fmod_result({apis[va]}u, eax);\n'
        changed = True
        if call in body:
            return body
        body, count = re.subn(r'(?m)^    (?=RECOMP_FLAGS_OUT\(\); esp \+=)', call + '    ', body)
        if count != 1:
            raise ValueError(f'FMOD result epilogue changed: {va:08X}, count={count}')
        return body
    text = re.sub(r'^void sub_([0-9A-F]{8})\(void\) \{.*?(?=^void sub_|\Z)', instrument, text, flags=re.M | re.S)
    declaration = 'extern void ss_fmod_result(uint32_t api, uint32_t result);\n'
    if changed and declaration not in text:
        text = text.replace('#include "functions.h"\n', '#include "functions.h"\n' + declaration, 1)
    return text


def apply_host_adapter(spec, address, text):
    # Verified exported FMOD 4.28.9 stdcall entry points. Keep the original
    # implementation and ABI; host diagnostics may adjust init arguments.
    if spec['name'] == 'fmodex':
        text = adapt_fmod_native(text)
        text = hook_fmod_results(text)
        for va in (0x1004B527, 0x1004B389, 0x1004B3D1, 0x1004B434):
            marker = f'    RECOMP_ENTER(0x{va:08X}u);'
            text = text.replace(marker, marker + f'\n    RECOMP_REGS_OUT(); ss_audio_entry(0x{va:08X}u); RECOMP_REGS_IN();')
    if spec["name"] == "splitsecond":
        from port_settings_hooks import settings_hooks
        text = settings_hooks(text, scopes=False)  # retain QA reads and defer scopes until the build
    for name, hook_address, hook in HOST_HOOKS:
        if spec["name"] == name and address == hook_address:
            text = hook(address, text)
    return text


def module_source(spec):
    if "source" in spec:
        return Path(spec["source"])
    return ROOT / spec["path"]


def prepare(spec, output_root=None):
    """Read a pinned image. Rebase onto spec['base'] when the file ImageBase differs.

    Crashday does this in tools/pe_rebase.py (PE32 HIGHLOW relocs only) and writes
    generated/input. android/host/pe.c maps that image and does not apply relocs.
    """
    source = module_source(spec)
    raw = source.read_bytes()
    expected = spec["sha256"]
    if expected.startswith("TBD"):
        raise ValueError(f"SHA-256 is not pinned yet ({expected}): {source}")
    if digest(raw) != expected:
        raise ValueError(f"Original SHA-256 mismatch: {source}")
    pe = pefile.PE(data=raw, fast_load=True)
    try:
        if pe.FILE_HEADER.Machine != 0x14C or pe.OPTIONAL_HEADER.Magic != 0x10B:
            raise ValueError(f"Expected PE32 i386: {source}")
        base = int(spec["base"], 0)
        old_base = pe.OPTIONAL_HEADER.ImageBase
        if old_base != base:
            if not spec.get("has_relocs", True):
                raise ValueError(f"Base {old_base:#x} != planned {base:#x} and has_relocs is false: {source}")
            raw, _info = rebase_image(raw, base)
            if rebase_image(raw, old_base)[0] != source.read_bytes():
                raise ValueError(f"Reverse relocation failed: {source}")
    finally:
        pe.close()
    target = (output_root or ROOT / "generated") / "input" / spec["file"]
    target.parent.mkdir(parents=True, exist_ok=True)
    target.write_bytes(raw)
    return target, digest(raw)


def check_ranges(specs):
    spans = []
    for spec in specs:
        base = int(spec["base"], 0)
        size = int(spec["size_of_image"], 0)
        spans.append((base, base + size, spec["name"]))
    spans.sort()
    for (a0, a1, an), (b0, b1, bn) in zip(spans, spans[1:]):
        if b0 < a1:
            raise ValueError(f"Module range overlap: {an} {a0:#x}..{a1:#x} and {bn} {b0:#x}..{b1:#x}")


def validate_present(spec):
    source = module_source(spec)
    if not source.is_file():
        print(f"warning: skip {spec['name']}: missing {source}", file=sys.stderr)
        return False
    raw = source.read_bytes()
    expected = spec["sha256"]
    if str(expected).startswith("TBD"):
        print(f"warning: {spec['name']} file present but sha256 is {expected}; not hashed", file=sys.stderr)
        return True
    got = digest(raw)
    if got != expected:
        raise ValueError(f"Original SHA-256 mismatch: {source} got {got}")
    pe = pefile.PE(data=raw, fast_load=True)
    try:
        if pe.FILE_HEADER.Machine != 0x14C or pe.OPTIONAL_HEADER.Magic != 0x10B:
            raise ValueError(f"Expected PE32 i386: {source}")
        pinned = int(spec["base"], 0)
        preferred = pe.OPTIONAL_HEADER.ImageBase
        if preferred != pinned and not spec.get("has_relocs"):
            raise ValueError(f"{spec['name']} needs rebase {preferred:#x} -> {pinned:#x} but has no relocs")
        size = pe.OPTIONAL_HEADER.SizeOfImage
        if size != int(spec["size_of_image"], 0):
            raise ValueError(f"{spec['name']} SizeOfImage {size:#x} != pin {spec['size_of_image']}")
    finally:
        pe.close()
    print(f"Validated {spec['file']}: {expected}", flush=True)
    return True


def game_splits(spec):
    """The pinned file layout of the game module; the other modules are split by size."""
    if spec['name'] != 'splitsecond':
        return None
    from settings_pipeline import SPLITS
    return SPLITS


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--module", action="append", help="Module name from config/modules.json")
    parser.add_argument('--function', action='append', type=lambda s: int(s, 0),
                        help='Replace individual functions in existing generated translation units')
    parser.add_argument("--prepare-only", action="store_true",
                        help="Validate pinned files and hashes. Skip a module whose file is missing. Do not write generated C.")
    parser.add_argument("--discover-only", action="store_true",
                        help="Discover functions without codegen; write research/<module>-discovery.json.")
    parser.add_argument('--scratch-dir', type=Path, help='Use an isolated generated tree (seed owning TUs before incremental use)')
    parser.add_argument('--input-image', type=Path, help='Private snapshot for scratch incremental validation; hash is pinned in-memory only')
    parser.add_argument('--x87-locals', type=Path, help='Experimental x87 locals whitelist JSON')
    args = parser.parse_args()
    if args.input_image and (not args.scratch_dir or not args.function):
        parser.error('--input-image requires --scratch-dir and incremental --function')
    output_root = args.scratch_dir.resolve() if args.scratch_dir else ROOT / 'generated'

    if args.function and (not args.module or len(args.module) != 1 or args.prepare_only or args.discover_only):
        parser.error('--function requires exactly one --module and code generation mode')
    if args.prepare_only and args.discover_only:
        parser.error("--prepare-only and --discover-only are mutually exclusive")
    specs = json.loads((ROOT / "config/modules.json").read_text(encoding="utf-8"))["modules"]
    known = {m["name"] for m in specs}
    x87_requested = None
    x87_seen = set()
    if args.x87_locals:
        if args.prepare_only or args.discover_only:
            parser.error('--x87-locals requires code generation')
        document = json.loads(args.x87_locals.read_text(encoding='utf-8'))
        if not isinstance(document, dict) or not isinstance(document.get('functions'), list):
            parser.error('x87 locals whitelist must contain a functions array')
        x87_requested = {}
        for item in document['functions']:
            if not isinstance(item, dict) or item.get('module') not in known:
                parser.error('each x87 locals function needs a known module and va')
            try:
                address = int(item['va'], 0)
            except (KeyError, TypeError, ValueError):
                parser.error('each x87 locals va must be a hexadecimal string')
            if not 0 <= address <= 0xffffffff:
                parser.error('x87 locals va outside 32-bit address space')
            x87_requested.setdefault(item['module'], set()).add(address)
    if args.module and set(args.module) - known:
        parser.error("Unknown module: " + ", ".join(sorted(set(args.module) - known)))
    selected = [m for m in specs if not args.module or m["name"] in args.module]
    check_ranges(specs)
    if args.prepare_only:
        for spec in selected:
            if spec.get("excluded") and spec.get("native"):
                print(f"note: {spec['name']} is native/excluded from the stock APK (still hash-checked when the file exists)", flush=True)
            validate_present(spec)
        return
    for spec in selected:
        started = time.monotonic()
        if spec.get("excluded"):
            print(f"skip lift {spec['name']}: native/excluded", flush=True)
            continue
        if not module_source(spec).is_file():
            print(f"warning: skip {spec['name']}: missing {module_source(spec)}", file=sys.stderr)
            continue
        if args.discover_only:
            validate_present(spec)
            if int(spec["base"], 0) != pefile.PE(str(module_source(spec)), fast_load=True).OPTIONAL_HEADER.ImageBase:
                raise ValueError("Discovery requires an image already at its pinned base")
            catalog, options = catalog_options(spec)
            info, imports, decoder, functions, rejected = collect_functions(
                module_source(spec), catalog, set(), label=spec["file"], compact=True,
                optional_entries=set(), **options)
            catalog = dict(module=spec["name"], sha256=spec["sha256"],
                           function_count=len(functions),
                           entries=[hex(a) for a in sorted(functions)], rejected_entries=rejected,
                           scope="Entry-point reachable graph and discovered callbacks; no full pointer-table seeding")
            (ROOT / "research" / (spec["name"] + "-discovery.json")).write_text(
                json.dumps(catalog, indent=2) + "\n", encoding="utf-8")
            print(f"Discovered {spec['name']}: {len(functions)} functions, {len(rejected)} rejected entries", flush=True)
            continue
        if args.input_image:
            spec = dict(spec, source=str(args.input_image.resolve()), sha256=digest(args.input_image.read_bytes()))
        directory = output_root / spec["name"]
        directory.mkdir(parents=True, exist_ok=True)
        binary, image_hash = prepare(spec, output_root)
        parsed = analyze_pe(str(binary))
        imports = build_iat_map(parsed)
        catalog, options = catalog_options(spec)
        if args.function:
            # Incremental regeneration replaces a complete owning TU, preserving its peers.
            import re
            requested = set(args.function)
            report_path = directory / 'report.json'
            previous_bytes = report_path.read_bytes()
            previous = json.loads(previous_bytes)
            game = spec['name'] == 'splitsecond'
            if game:
                from generated_roster import inventory, owners
                if previous.get('module') != spec['file']:
                    raise ValueError('Wrong incremental module report')
                import settings_pipeline
                if not args.input_image and (previous.get('image_sha256') != image_hash
                                             or previous.get('original_sha256') != spec['sha256']):
                    raise ValueError('Incremental image differs from report; regenerate the full module')
                units = inventory(directory, previous, partial=bool(args.scratch_dir))
                settings_pipeline.check_seed(previous, units, bool(args.scratch_dir))
                touched = [(source, addresses) for source, (addresses, _) in units.items()
                           if requested.intersection(addresses)]
            else:
                touched = []
                for source in directory.glob('functions_*.c'):
                    addresses = {int(a, 16) for a in re.findall(r'^void sub_([0-9A-F]{8})\(void\)', source.read_text(), re.M)}
                    if requested & addresses:
                        touched.append((source, addresses))
            if requested - set().union(*(a for _, a in touched)):
                raise ValueError('Incremental entries must already exist; run a full module lift for new entries')
            all_entries = [int(a, 0) for a in previous['dispatch_entries']]
            replacements = {}
            for source, addresses in touched:
                _, imports, decoder, functions, rejected = collect_functions(
                    binary, [{'address': a} for a in addresses], compact=True, **options)
                functions = {a: f for a, f in functions.items() if a in addresses}
                scratch = (output_root / '.incremental' if args.scratch_dir else ROOT / '.relay-scratch/p2/incremental') / spec['name']
                report = emit_functions(scratch, imports, decoder, functions, header_name='functions.h',
                                        chunk_prefix='replacement', additional_entries=all_entries,
                                        x87_locals=None if x87_requested is None else x87_requested.get(spec['name'], set()))
                x87_seen.update((spec['name'], int(a, 0)) for a in report.get('x87_locals', {}))
                if game:
                    data = settings_pipeline.replacement(scratch, report['sources'], source)
                    replacements[source] = settings_pipeline.adapt_unit(
                        spec, source, addresses, data, apply_host_adapter)
                else:
                    body = '\n'.join((scratch / name).read_text() for name in report['sources'])
                    source.write_text(apply_host_adapter(spec, 0, body))
            if game:
                if (report_path.read_bytes() != previous_bytes
                        or inventory(directory, previous, partial=bool(args.scratch_dir)) != units):
                    raise ValueError('Incremental source selection or inputs changed during regeneration')
                settings_pipeline.install(units, replacements)
            print(f'Updated {spec["name"]}: {len(requested)} requested functions in {len(touched)} TUs', flush=True)
            continue
        info, imports, decoder, functions, rejected = collect_functions(
            binary, catalog, set(), label=spec["file"], compact=True,
            optional_entries=set(), **options)
        report = emit_functions(directory, imports, decoder, functions,
                                label=spec["file"], header_name="functions.h", chunk_prefix="functions",
                                x87_locals=None if x87_requested is None else x87_requested.get(spec['name'], set()),
                                splits=game_splits(spec))
        x87_seen.update((spec['name'], int(a, 0)) for a in report.get('x87_locals', {}))
        if spec['name'] == 'splitsecond':
            import settings_pipeline
            planned = dict(report, status='GENERATED', dispatch_entries=[hex(a) for a in sorted(functions)])
            settings_pipeline.full_lift(directory, planned, spec, apply_host_adapter)
        elif HOST_HOOKS or spec['name'] == 'fmodex':
            for relative in report["sources"]:
                source = directory / relative
                text = source.read_text(encoding="utf-8")
                source.write_text(apply_host_adapter(spec, 0, text), encoding="utf-8")
        report.update(status="GENERATED", module=spec["file"],
                      wall_seconds=round(time.monotonic() - started, 3),
                      original_sha256=spec["sha256"], image_sha256=image_hash,
                      rejected_entries=rejected,
                      rejected_details=decoder.rejected_details,
                      dispatch_entries=[hex(a) for a in sorted(functions)])
        (directory / "report.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
        print(f"Generated {spec['name']}: {len(functions)} functions", flush=True)
    if x87_requested is not None:
        for module, addresses in sorted(x87_requested.items()):
            for address in sorted(addresses):
                if (module, address) not in x87_seen:
                    print(f'x87 locals {module} {address:08X}: rejected: function not generated', file=sys.stderr, flush=True)
    if not args.prepare_only and not args.discover_only and not args.module:
        entries, headers, module_lines = [], [], []
        for spec in specs:
            report_path = ROOT / "generated" / spec["name"] / "report.json"
            if not report_path.exists():
                continue
            report = json.loads(report_path.read_text(encoding="utf-8"))
            if report.get("status") != "GENERATED":
                continue
            # Keep the loader's module manifest paired with the generated dispatch.
            if digest((ROOT / 'generated/input' / spec['file']).read_bytes()) != report['image_sha256']:
                raise ValueError(f'Stale generated image: {spec["file"]}')
            entries.extend(int(a, 0) for a in report["dispatch_entries"])
            headers.append(f'{spec["name"]}/functions.h')
            module_lines.append('{"%s", "%s", %su, %d, 0},' % (
                spec['file'], spec['file'], spec['base'], int(spec.get('exe', False))))
        if entries:
            emit_dispatch(ROOT / "generated/dispatch.c", entries, headers)
            (ROOT / 'generated/modules.inc').write_text('\n'.join(module_lines) + '\n')


if __name__ == "__main__":
    main()
