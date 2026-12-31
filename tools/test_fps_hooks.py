"""Validate timing hook anchors against this worktree's prepared guest sources."""
from pathlib import Path
import json
import re

from fps_hooks import RINGS, fps_hooks
from port_settings_hooks import settings_hooks

ROOT = Path(__file__).resolve().parents[1]

PROTOTYPES = {
    0x4B2760: b'extern unsigned ss_fps_counter_step(unsigned);',
    0x7C7B40: b'extern float ss_fps_rewind_scale(void);',
    0xAB2630: b'extern unsigned ss_fps_rewind_limit(unsigned);',
    0x8D2420: b'extern float ss_fps_retention(float);',
}


def check_prototypes(text, present):
    lf = text.replace(b'\r\n', b'\n')
    for ending in (b'\n', b'\r\n'):
        source = lf.replace(b'\n', ending)
        out = fps_hooks(source)
        assert fps_hooks(out) == out
        assert fps_hooks(source.decode()).encode() == out
        for owner in present & PROTOTYPES.keys():
            proto = PROTOTYPES[owner]
            name = proto.split()[2].split(b'(')[0]
            assert out.count(proto + ending) == 1, (name, ending)
            assert out.index(proto) < out.index(f'void sub_{owner:08X}(void)'.encode())
            cached = out.replace(proto + ending, b'')
            assert name + b'(' in cached
            # A fresh lift may already hold other hooks' declarations above this one, so the restored
            # declaration can move up; nothing else may change and it must still precede its use.
            restored = fps_hooks(cached)
            assert sorted(restored.splitlines(True)) == sorted(out.splitlines(True)), name
            assert restored.count(proto + ending) == 1 and restored.index(proto) < restored.index(name + b'(', restored.index(proto) + len(proto))
            assert restored.replace(proto + ending, b'') == cached
            for bad in (cached.replace(b'#include "functions.h"', b''),
                        out.replace(proto, b'extern int ' + name + b'(void);'),
                        out.replace(proto, proto + ending + proto),
                        cached + ending + proto + ending):
                try:
                    fps_hooks(bad)
                except ValueError:
                    continue
                raise AssertionError(f'unsafe declaration accepted for {name!r}')


def unhooked(text):
    """The lift without the two hooks below (a fresh lift already contains them)."""
    text = re.sub(rb'^extern float ss_fps_(?:rewind_scale|retention)\([^\r\n]*\r?\n', b'', text, flags=re.M)
    text = re.sub(rb'^    if \(ss_fps_rewind_scale\(\) != 1\.0f\)[^\r\n]*\r?\n', b'', text, flags=re.M)
    text = text.replace(b'ss_fps_retention(sse_f32(MEM32(0xBA1C68)))', b'sse_f32(MEM32(0xBA1C68))')
    assert b'ss_fps_rewind_scale' not in text and b'ss_fps_retention' not in text
    return text


def run():
    owners = {owner for owner, *_ in RINGS} | {0x4B2760, 0x4B5080, 0x4AF900, 0x7C7B40, 0xAB2630, 0x8D2420}
    seen = set()
    changed = 0
    for path in (ROOT / 'generated/splitsecond').glob('functions_*.c'):
        text = path.read_bytes()
        present = {a for a in owners if f'void sub_{a:08X}(void)'.encode() in text}
        if not present:
            continue
        seen |= present
        if present & PROTOTYPES.keys():
            check_prototypes(text, present)
        out = fps_hooks(text)
        assert fps_hooks(out) == out, path
        for owner, site, old, new in RINGS:
            if owner not in present:
                continue
            line = next(s for s in out.splitlines() if f'0x{site:08X}:'.encode() in s)
            assert new.encode() in line.split(b'/*')[0]
            bad = text.replace(f'0x{site:08X}:'.encode(), b'BAD:')
            try:
                fps_hooks(bad)
            except ValueError:
                pass
            else:
                raise AssertionError(f'missing anchor accepted: {site:X}')
            changed += 1
        if 0x4B2760 in present:
            assert b'ss_fps_counter_step(0)' in out
            for identity in (b'MEM32(esi + 0x1A738) + ebp', b'MEM32(ebx + 0x1A748) + 1'):
                assert identity in out, identity
        if 0x7C7B40 in present:
            assert b'ss_fps_rewind_scale' in out
            bare = unhooked(text)
            assert sorted(fps_hooks(bare).splitlines()) == sorted(out.splitlines())
            bad = bare.replace(b'0x007C7B58:', b'BAD:')
            try: fps_hooks(bad)
            except ValueError: pass
            else: raise AssertionError('missing moving rewind anchor accepted')
        if 0xAB2630 in present:
            assert out.count(b'ss_fps_rewind_limit(180)') == 2
            assert out.count(b'ss_fps_rewind_limit(10)') == 1
        if 0x8D2420 in present:
            assert b'ss_fps_retention(sse_f32(MEM32(0xBA1C68)))' in out
            bare = unhooked(text)
            assert sorted(fps_hooks(bare).splitlines()) == sorted(out.splitlines())
            bad = bare.replace(b'0x008D247C:', b'BAD:')
            try: fps_hooks(bad)
            except ValueError: pass
            else: raise AssertionError('missing boost retention anchor accepted')
        if 0x4AF900 in present:
            qa = settings_hooks(text)
            for key in (1, 2, 3, 4):
                assert f'ss_port_qa_value({key})'.encode() in qa
    assert owners == seen, owners - seen
    assert changed == 6, changed
    spec = json.loads((ROOT / 'android/port.json').read_text(encoding='utf-8'))
    row = next(r for r in spec['options'] if r['key'] == 'slow_motion_60')
    assert row['default'] is False and row['live'] and row['section'] == 'picture'
    for field in ('title', 'hint'):
        assert set(row[field]) == set(spec['app']['languages'])
    for entry in spec['app']['licenses']:
        assert (ROOT / 'android/app' / entry['path']).is_file()
    print('PASS: four explicit FPS prototypes (LF/CRLF, cached and invalid inputs), six rewind constants, moving rewind/boost decay anchors, counter flags, QA scaler, seven languages and licenses')


if __name__ == '__main__':
    run()
