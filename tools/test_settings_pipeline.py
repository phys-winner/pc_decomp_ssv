"""Check settings hooks after the package build's address folding and x87 split."""
from collections import Counter
import os
from pathlib import Path
import sys

import build_android as build
import call_facts
import guest_address
from port_settings_hooks import check_matches, settings_hooks

ROOT = Path(__file__).resolve().parents[1]


def run():
    generated = ROOT / 'generated'
    sources, _ = build.generated_sources(generated, build.STOCK_EXCLUDED_MODULES)
    facts = call_facts.load(sources, [*build.NATIVE_KERNELS, *(a for a, _ in build.NATIVE_BLOCKS)])
    counts = Counter()
    native = set()
    for source in sources:
        if source.parent != generated / 'splitsecond':
            continue
        folded = guest_address.fold(build.release_stores(source.read_bytes(), native), facts['splitsecond'])
        matches = {}
        patched = settings_hooks(folded, matches=matches)
        counts.update(matches)
        build.native_kernels(patched, native)
    check_matches(counts)
    build.check_native_applied(native)
    for key in counts:
        damaged = dict(counts)
        damaged[key] = 0
        try:
            check_matches(damaged)
        except RuntimeError as error:
            assert key in str(error)
        else:
            raise AssertionError('missing hook accepted: ' + key)
    for variant in ('shared', 'parallel-guest'):
        for unit, pc in (('0026', '0047AE82'), ('0027', '0047D39B'), ('0243', '0080E3AA')):
            source = generated / 'splitsecond' / f'functions_{unit}.c'
            raw = source.read_bytes()
            for folded in (False, True):
                text = guest_address.fold(raw, facts['splitsecond']) if folded else raw
                patched = settings_hooks(text)
                assert settings_hooks(patched) == patched
                patched = build.native_kernels(patched, set())
                # Both library variants use the same text pipeline and lean/split defaults.
                parts = ([build.x87_part(patched, lean) for lean in (False, True)]
                         if source.name in build.X87_SPLIT_TUS else [patched])
                lines = [line for part in parts for line in part.decode().splitlines() if f'/* 0x{pc}:' in line]
                assert len(lines) == 1 and lines[0].lstrip().startswith('if ('), lines
                assert ('MEM8_D(' in lines[0]) == folded, lines
            print(f'PASS {variant} {unit}: fold -> hooks -> native -> x87; guard survives once')
    for key, count in sorted(counts.items()):
        print(f'{key}={count}')
    print(f'PASS native entries={len(native)}; zero-count rejection for every settings pattern')


if __name__ == '__main__':
    run()
